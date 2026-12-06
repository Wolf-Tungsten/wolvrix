#include "transform/grhsim-stage2/stage2.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "transform/grhsim-stage1/stage1.hpp"

#include <bit>
#include <cmath>
#include <numeric>
#include <queue>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

namespace wolvrix::lib::transform::stage2 {
namespace {
using namespace core;

class GateLess {
public:
    bool operator()(const Gate& left, const Gate& right) const
    {
        return std::ranges::lexicographical_compare(left, right, {}, &OperationId::index, &OperationId::index);
    }
};

bool readsInCompute(const Graph& graph, ValueId value, OperationId operation)
{
    const auto args = graph.opOperands(operation);
    if (isDelayedDisplay(graph, operation))
        return std::ranges::find(args.first(2), value) != args.first(2).end();
    return true;
}
} // namespace

void coarsenGraph(const Graph& graph, Schedule& schedule, std::size_t)
{
    auto units = effectTopologicalOperations(graph);
    std::erase_if(units, [&](const auto op) {
        return schedule.cones.operations.at(op) != Cone::Compute;
    });
    schedule.units = std::move(units);
}

namespace {

constexpr uint32_t noUnit = UINT32_MAX;

uint64_t hashSource(uint64_t value)
{
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}
} // namespace

void addSource(WakeSources& set, uint32_t index, bool state)
{
    // A bitwise-OR fingerprint makes a repeated source idempotent. Independent
    // lanes retain the set semantics through reconvergent data dependencies.
    const uint64_t key = static_cast<uint64_t>(index) * 2 + state;
    const auto hash = hashSource(key + UINT64_C(0x9e3779b97f4a7c15));
    for (std::size_t lane = 0; lane < set.size(); ++lane)
        set[lane] |= UINT64_C(1) << ((hash >> (lane * 8)) & 63);
}

void includeSources(WakeSources& into, const WakeSources& from)
{
    for (std::size_t lane = 0; lane < into.size(); ++lane)
        into[lane] |= from[lane];
}

std::size_t sourceWeight(const WakeSources& left, const WakeSources& right)
{
    double count = 0;
    for (std::size_t i = 0; i < left.size(); ++i) {
        const int occupied = std::popcount(right[i]);
        const int unique = std::popcount(left[i] & ~right[i]);
        if (occupied + unique == 64)
            return 256; // Saturation is not evidence of a cheap merge.
        count += std::log1p(static_cast<double>(unique) / (64 - occupied - unique)) /
                 -std::log1p(-1.0 / 64);
    }
    return static_cast<std::size_t>(std::round(count / left.size()));
}

namespace {
bool sameSources(const WakeSources& left, const WakeSources& right)
{
    // A saturated filter cannot distinguish broad cones. Only use equality
    // for fingerprints whose lanes still distinguish added sources.
    return left == right && std::ranges::all_of(left, [](uint64_t lane) {
        return std::popcount(lane) <= 20;
    });
}

long double sourceOverlap(const WakeSources& left, const WakeSources& right)
{
    unsigned common = 0;
    unsigned combined = 0;
    for (std::size_t lane = 0; lane < left.size(); ++lane) {
        common += std::popcount(left[lane] & right[lane]);
        combined += std::popcount(left[lane] | right[lane]);
    }
    return combined ? static_cast<long double>(common) / combined : 1.0L;
}

struct Unit {
    NodeKind kind = NodeKind::Combinational;
    uint32_t weight = 1;
    uint32_t component = 0;
    bool external = false;
};

bool profitableMerge(const Graph& graph, const Schedule& schedule, const Node& left, const Node& right,
                     const WakeSources& leftSources, const WakeSources& rightSources,
                     std::size_t leftWeight, std::size_t rightWeight)
{
    if (std::ranges::any_of(leftSources, [](uint64_t lane) { return std::popcount(lane) > 56; }) ||
        std::ranges::any_of(rightSources, [](uint64_t lane) { return std::popcount(lane) > 56; }))
        return false;
    // Each matching value loses one cross-node publication edge to the right
    // node, even when another node still consumes it.
    std::vector<uint32_t> operands;
    for (const auto member : right.members)
        for (const auto operand : graph.opOperands(member))
            operands.push_back(operand.index);
    std::ranges::sort(operands);
    std::size_t saved = 0;
    for (const auto member : left.members)
        for (const auto result : graph.opResults(member))
            saved += std::ranges::binary_search(operands, result.index);
    const auto overlap = schedule.fixedCost ? sourceOverlap(leftSources, rightSources) : 0.0L;
    // A small neighboring node can save an invocation even with no value edge.
    constexpr std::size_t smallNodeMembers = 16;
    constexpr long double minNeighborOverlap = 0.5L;
    if (!saved && (std::min(left.members.size(), right.members.size()) > smallNodeMembers ||
                   overlap < minNeighborOverlap))
        return false;
    const auto extra = static_cast<long double>(leftWeight) * sourceWeight(rightSources, leftSources) +
                       static_cast<long double>(rightWeight) * sourceWeight(leftSources, rightSources);
    const auto benefit = static_cast<long double>(schedule.boundaryCost) * saved + schedule.fixedCost * overlap;
    return benefit > schedule.wakeCost * extra;
}

} // namespace

void partitionGraph(const Graph& graph, Schedule& schedule, std::size_t threads)
{
    if (!schedule.capacity)
        throw std::invalid_argument("Stage-two partition capacity must be positive");
    const auto& units = schedule.units;
    schedule.nodes.clear();
    schedule.compute.clear();
    schedule.states.clear();
    schedule.boundaries.clear();
    schedule.copies.clear();
    schedule.decodeFamilies.clear();
    schedule.duplicateMetrics.reset();
    schedule.epsilon = 0.0;
    auto& metrics = schedule.partitionMetrics;
    metrics = {.units = units.size()};
    if (units.empty())
        return;
    if (units.size() >= noUnit)
        throw std::invalid_argument("Too many stage-two partition units");
    const auto operations = graph.operations();
    const auto maxOp = std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<uint32_t> positions(static_cast<std::size_t>(maxOp) + 1, noUnit);
    std::vector<Unit> rows(units.size());
    for (uint32_t i = 0; i < units.size(); ++i)
        positions[units[i].index] = i;

    // Count dependencies first, then allocate their packed CSR rows once.
    // State read contributions use declaration identity. Other sources use
    // value identity, which distinguishes individually published held results.
    std::vector<std::size_t> offsets(units.size() + 1);
    stage1::parallelFor(units.size(), threads, [&](std::size_t i) {
        auto& row = rows[i];
        const auto operation = units[i];
        const auto kind = graph.opKind(operation);
        row.external = operationEffect(graph, operation) == OpEffect::External;
        if (isWrite(kind))
            row.kind = NodeKind::Write;
        else if (isCall(kind))
            row.kind = NodeKind::Call;
        if (kind == stage1::fixedPoint) {
            const auto name = readAttribute<std::string>(graph, operation, "bodyGraph").value();
            const auto* body = graph.owner().findGraph(name);
            if (!body)
                throw std::invalid_argument("Missing fixed-point body " + name);
            row.weight = std::max<std::size_t>(1, body->operations().size());
        }
        if (row.kind == NodeKind::Combinational && !row.external)
            offsets[i + 1] = graph.opOperands(operation).size();
    });
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    struct Operand { uint32_t producer; uint32_t value; };
    std::vector<Operand> inputs(offsets.back());
    std::vector<WakeSources> sources(units.size());
    stage1::parallelFor(units.size(), threads, [&](std::size_t i) {
        const auto operation = units[i];
        const auto& row = rows[i];
        if (row.kind != NodeKind::Combinational || row.external)
            return;
        const auto operands = graph.opOperands(operation);
        for (std::size_t j = 0; j < operands.size(); ++j)
            inputs[offsets[i] + j] = {positions[graph.valueDef(operands[j]).index], operands[j].index};
        if (isRead(graph.opKind(operation)))
            addSource(sources[i], stateDeclaration(graph, operation).index, true);
    });
    metrics.dependencyOperands = inputs.size();
    metrics.sourceBytes = positions.capacity() * sizeof(positions[0]) + rows.capacity() * sizeof(Unit) +
                          offsets.capacity() * sizeof(offsets[0]) + inputs.capacity() * sizeof(Operand) +
                          sources.capacity() * sizeof(WakeSources);
    uint32_t component = 0;
    for (uint32_t i = 0; i < units.size(); ++i) {
        auto& row = rows[i];
        if (row.external || row.kind == NodeKind::Call) {
            row.component = ++component;
            ++component;
            continue;
        }
        row.component = component;
        for (auto j = offsets[i]; j < offsets[i + 1]; ++j) {
            const auto [producer, value] = inputs[j];
            if (producer != noUnit && rows[producer].kind == NodeKind::Combinational &&
                !rows[producer].external)
                includeSources(sources[i], sources[producer]);
            else
                addSource(sources[i], value, false);
        }
        // Within an effect interval source sets grow along every pure edge.
        // Equal source hashes can therefore be made adjacent in a valid order.
    }

    std::vector<uint32_t> ordered;
    ordered.reserve(units.size());
    for (uint32_t i = 0; i < units.size(); ++i)
        if (rows[i].kind == NodeKind::Combinational)
            ordered.push_back(i);
    const auto key = [&](uint32_t i) {
        // Bitwise inclusion implies lexicographic ordering. Dependencies with
        // equal fingerprints retain their original topological positions.
        return std::tuple{rows[i].component, sources[i], i};
    };
    std::ranges::sort(ordered, [&](uint32_t left, uint32_t right) { return key(left) < key(right); });
    auto candidates = stage1::readDecodeFamilies(graph);
    std::vector<uint32_t> decoder(candidates.empty() ? 0 : units.size(), noUnit);
    for (auto& family : candidates) {
        uint32_t first = noUnit;
        for (const auto& entry : family.rows) {
            const auto i = positions[entry.operation.index];
            if (i == noUnit) {
                first = noUnit;
                break;
            }
            if (first == noUnit || key(i) < key(first))
                first = i;
        }
        if (first == noUnit)
            continue;
        // Anchor the family at its earliest member. All operand producers
        // must already be available there and effects must keep their order.
        const bool atomic = std::ranges::all_of(family.rows, [&](const auto& entry) {
            const auto i = positions[entry.operation.index];
            if (rows[i].component != rows[first].component)
                return false;
            return std::ranges::all_of(std::span(inputs).subspan(offsets[i], offsets[i + 1] - offsets[i]),
                [&](const Operand& operand) {
                    const auto producer = operand.producer;
                    return producer == noUnit || rows[producer].kind != NodeKind::Combinational ||
                           rows[producer].external || key(producer) < key(first);
                });
        });
        if (!atomic)
            continue;
        for (const auto& entry : family.rows)
            decoder[positions[entry.operation.index]] = static_cast<uint32_t>(schedule.decodeFamilies.size());
        metrics.units -= family.rows.size() - 1;
        schedule.decodeFamilies.push_back(std::move(family));
    }
    std::map<uint32_t, std::map<Gate, NodeId, GateLess>> writers;
    std::vector<std::size_t> weights;
    std::vector<WakeSources> nodeSources;
    std::vector<uint32_t> nodeComponents;
    std::vector<uint8_t> movable;
    const auto registerNode = [&](NodeKind kind, Gate gate, uint32_t i) {
        const auto& row = rows[i];
        schedule.nodes.push_back({kind, std::move(gate), {}});
        weights.push_back(0);
        nodeSources.push_back(sources[i]);
        nodeComponents.push_back(row.component);
        movable.push_back(!row.external && row.weight <= schedule.capacity);
    };
    const auto fits = [&](std::size_t left, std::size_t right) {
        return left <= schedule.capacity && right <= schedule.capacity - left;
    };
    std::vector<NodeId> decodeNodes(schedule.decodeFamilies.size(), noNode);
    for (const auto i : ordered) {
        const auto& row = rows[i];
        if (!decoder.empty() && decoder[i] != noUnit) {
            const auto family = decoder[i];
            auto& node = decodeNodes[family];
            if (node == noNode) {
                node = schedule.nodes.size();
                registerNode(row.kind, {}, i);
                schedule.nodes[node].decodeFamily = family;
                weights[node] = 1;
                movable[node] = false;
            }
            schedule.nodes[node].members.push_back(units[i]);
            continue;
        }
        auto destination = schedule.nodes.size();
        if (destination && movable.back() && !row.external && nodeComponents.back() == row.component &&
            fits(weights.back(), row.weight) && sameSources(nodeSources.back(), sources[i])) {
            --destination;
            ++metrics.sourceMerges;
        } else {
            registerNode(row.kind, {}, i);
        }
        schedule.nodes[destination].members.push_back(units[i]);
        weights[destination] += row.weight;
    }
    // Assign effect nodes by the original topological order. Node IDs still
    // break ties between independent effects in the existing order pass.
    for (uint32_t i = 0; i < units.size(); ++i) {
        const auto& row = rows[i];
        if (row.kind == NodeKind::Combinational)
            continue;
        auto destination = schedule.nodes.size();
        auto gate = eventGate(graph, units[i]);
        if (row.kind == NodeKind::Write) {
            const auto state = stateDeclaration(graph, units[i]);
            destination = writers[state.index].try_emplace(gate, destination).first->second;
        }
        if (destination == schedule.nodes.size())
            registerNode(row.kind, std::move(gate), i);
        schedule.nodes[destination].members.push_back(units[i]);
    }

    // Reverse order moves a private producer to its common consumer without
    // inserting an alternate path between the two nodes. Outside-Compute and
    // phase-visible users still require the value to be published.
    std::vector<uint32_t> owners(units.size(), noUnit);
    for (uint32_t node = 0; node < schedule.nodes.size(); ++node)
        for (const auto member : schedule.nodes[node].members)
            owners[positions[member.index]] = node;
    const std::unordered_set<ValueId, ValueIdHash> visible(schedule.cones.visible.begin(),
                                                          schedule.cones.visible.end());
    for (auto it = ordered.rbegin(); it != ordered.rend(); ++it) {
        const auto i = *it;
        const auto operation = units[i];
        const auto source = owners[i];
        if (!movable[source] || graph.opKind(operation) == stage1::fixedPoint)
            continue;
        uint32_t destination = noUnit;
        bool local = true;
        for (const auto value : graph.opResults(operation)) {
            if (visible.contains(value)) {
                local = false;
                break;
            }
            for (const auto& use : graph.valueUsers(value)) {
                const auto index = positions[use.operation.index];
                if (index == noUnit || (destination != noUnit && destination != owners[index])) {
                    local = false;
                    break;
                }
                destination = owners[index];
            }
            if (!local)
                break;
        }
        if (!local || destination == noUnit || source == destination ||
            !movable[destination] || schedule.nodes[destination].kind != NodeKind::Combinational ||
            nodeComponents[destination] != nodeComponents[source] ||
            !fits(weights[destination], rows[i].weight))
            continue;
        owners[i] = destination;
        weights[source] -= rows[i].weight;
        weights[destination] += rows[i].weight;
        ++metrics.privateMerges;
    }
    for (auto& node : schedule.nodes)
        node.members.clear();
    if (schedule.fixedCost)
        std::ranges::fill(nodeSources, WakeSources{});
    for (uint32_t i = 0; i < units.size(); ++i) {
        const auto owner = owners[i];
        schedule.nodes[owner].members.push_back(units[i]);
        if (schedule.fixedCost && rows[i].kind == NodeKind::Combinational)
            includeSources(nodeSources[owner], sources[i]);
    }

    // Moving a producer can require reordering its new node against its old
    // neighbors. A stable Kahn order restores that ordering before evaluating
    // profitable contractions of consecutive, same-interval pure nodes.
    const auto combCount = std::ranges::find_if(schedule.nodes, [](const Node& node) {
        return node.kind != NodeKind::Combinational;
    }) - schedule.nodes.begin();
    std::vector<uint32_t> indegree(combCount);
    std::vector<std::vector<uint32_t>> successors(combCount);
    for (const auto i : ordered) {
        const auto node = owners[i];
        for (auto j = offsets[i]; j < offsets[i + 1]; ++j) {
            const auto producer = inputs[j].producer;
            if (producer == noUnit || rows[producer].kind != NodeKind::Combinational)
                continue;
            const auto before = owners[producer];
            if (before != node) {
                successors[before].push_back(node);
                ++indegree[node];
            }
        }
    }
    std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<>> ready;
    std::size_t expected = 0;
    for (uint32_t node = 0; node < combCount; ++node) {
        if (schedule.nodes[node].members.empty())
            continue;
        ++expected;
        if (!indegree[node])
            ready.push(node);
    }
    std::vector<Node> compacted;
    compacted.reserve(schedule.nodes.size());
    std::size_t visited = 0;
    uint32_t previous = noUnit;
    while (!ready.empty()) {
        const auto node = ready.top();
        ready.pop();
        ++visited;
        auto& current = schedule.nodes[node];
        if (previous != noUnit && movable[previous] && movable[node] &&
            nodeComponents[previous] == nodeComponents[node] && fits(weights[previous], weights[node]) &&
            profitableMerge(graph, schedule, compacted.back(), current, nodeSources[previous],
                            nodeSources[node], weights[previous], weights[node])) {
            auto& destination = compacted.back().members;
            destination.insert(destination.end(), current.members.begin(), current.members.end());
            weights[previous] += weights[node];
            includeSources(nodeSources[previous], nodeSources[node]);
            ++metrics.beneficialMerges;
        } else {
            compacted.push_back(std::move(current));
            previous = node;
        }
        for (const auto next : successors[node])
            if (!--indegree[next])
                ready.push(next);
    }
    if (visited != expected)
        throw std::logic_error("Cyclic stage-two combination partition");
    for (std::size_t i = combCount; i < schedule.nodes.size(); ++i)
        compacted.push_back(std::move(schedule.nodes[i]));
    schedule.nodes = std::move(compacted);
}

void buildBoundaries(const Graph& graph, Schedule& schedule, std::size_t threads)
{
    const auto operations = graph.operations();
    const auto maxOperationIndex = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<NodeId> owners(static_cast<std::size_t>(maxOperationIndex) + 1, noNode);
    for (NodeId node = 0; node < schedule.nodes.size(); ++node)
        for (const auto operation : schedule.nodes[node].members)
            owners[operation.index] = node;
    const auto values = graph.values();
    const auto maxValueIndex = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
    constexpr uint8_t event = 1, output = 2, nba = 4;
    std::vector<uint8_t> flags(static_cast<std::size_t>(maxValueIndex) + 1);
    for (const auto operation : schedule.cones.event)
        for (const auto value : graph.opOperands(operation))
            flags[value.index] |= event;
    for (const auto operation : schedule.cones.output)
        for (const auto value : graph.opOperands(operation))
            flags[value.index] |= output;
    for (const auto& port : graph.outputPorts())
        flags[port.value.index] |= output;
    for (const auto& port : graph.inoutPorts()) {
        flags[port.out.index] |= output;
        flags[port.oe.index] |= output;
    }
    for (const auto operation : operations)
        if (isDelayedDisplay(graph, operation))
            for (const auto value : graph.opOperands(operation).subspan(2))
                flags[value.index] |= output;
    for (const auto& state : schedule.states)
        for (const auto operation : state.nba)
            for (const auto value : graph.opOperands(operation))
                flags[value.index] |= nba;

    constexpr std::size_t batchSize = 65536;
    std::vector<Boundary> rows(std::min(values.size(), batchSize));
    schedule.boundaries.clear();
    for (std::size_t first = 0; first < values.size(); first += batchSize) {
        const auto count = std::min(batchSize, values.size() - first);
        stage1::parallelFor(count, threads, [&](std::size_t i) {
            auto& row = rows[i];
            row = {};
            const auto value = values[first + i];
            row.producer = owners[graph.valueDef(value).index];
            for (const auto& user : graph.valueUsers(value)) {
                const auto consumer = owners[user.operation.index];
                if (consumer != noNode && consumer != row.producer &&
                    readsInCompute(graph, value, user.operation))
                    row.consumers.push_back(consumer);
            }
            std::ranges::sort(row.consumers);
            row.consumers.erase(std::unique(row.consumers.begin(), row.consumers.end()), row.consumers.end());
            row.event = flags[value.index] & event;
            row.output = flags[value.index] & output;
            row.nba = flags[value.index] & nba;
            if (!row.consumers.empty() || row.nba ||
                (row.producer != noNode && (row.event || row.output)))
                row.value = value;
        });
        for (std::size_t i = 0; i < count; ++i)
            if (rows[i].value)
                schedule.boundaries.push_back(std::move(rows[i]));
    }
}

Model evaluateModel(const Graph& graph, const Schedule& schedule, std::size_t threads)
{
    std::vector<double> contributions(schedule.boundaries.size());
    stage1::parallelFor(schedule.boundaries.size(), threads, [&](std::size_t i) {
        const auto& boundary = schedule.boundaries[i];
        if (boundary.producer != noNode && !boundary.consumers.empty()) {
            contributions[i] = stage1::activity(graph, boundary.value) *
                               static_cast<double>(boundary.consumers.size());
        }
    });
    Model model;
    for (std::size_t i = 0; i < contributions.size(); ++i) {
        const auto& boundary = schedule.boundaries[i];
        if (boundary.producer != noNode)
            model.edges += boundary.consumers.size();
        model.weightedEdges += contributions[i];
    }
    std::unordered_set<int64_t> writeGroups;
    for (const auto& node : schedule.nodes) {
        switch (node.kind) {
            case NodeKind::Combinational: ++model.combinational; break;
            case NodeKind::Write: {
                ++model.writes;
                ++model.writeSizes[node.members.size()];
                std::optional<int64_t> group;
                std::size_t writers = 0;
                std::size_t annotated = 0;
                bool homogeneous = true;
                for (const auto op : node.members) {
                    if (!isWrite(graph.opKind(op)))
                        continue;
                    ++writers;
                    const auto memberGroup = readAttribute<int64_t>(graph, op, stage1::writeGroupAttr);
                    if (!memberGroup)
                        continue;
                    ++annotated;
                    if (!group)
                        group = memberGroup;
                    else
                        homogeneous &= group == memberGroup;
                }
                if (!annotated)
                    break;
                if (!homogeneous || writers != annotated) {
                    model.mixedGroupWrites += annotated;
                } else if (writers == 1) {
                    ++model.singletonGroupWrites;
                } else {
                    writeGroups.insert(*group);
                    model.groupedWrites += writers;
                    ++model.writeGroupNodes;
                }
                break;
            }
            case NodeKind::Call: ++model.calls; break;
        }
        ++model.sizes[node.members.size()];
    }
    model.writeGroups = writeGroups.size();
    for (const auto& state : schedule.states) {
        if (!state.nba.empty()) {
            ++model.nbaStates;
            for (const auto op : state.nba)
                model.nbaGroupWrites += readAttribute<int64_t>(graph, op, stage1::writeGroupAttr).has_value();
        }
    }
    return model;
}

} // namespace wolvrix::lib::transform::stage2
