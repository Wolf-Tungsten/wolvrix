#include "transform/grhsim-partition/partition.hpp"

#include "structure-phases.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/agenda.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <ostream>
#include <stdexcept>
#include <tuple>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace op = dialect::grh::op;

struct Destination {
    NodeId node;
    std::size_t wakes;
    std::size_t values;
};

struct Candidate {
    NodeId producer = noNode;
    std::vector<Destination> destinations;
    std::size_t users = 0;
    std::size_t publishedValues = 0;
    std::size_t members = 0;
    double score = 0;
    bool phaseVisible = false;
};

bool cheapValue(const Graph& graph, ValueId value)
{
    return graph.valueType(value) == ValueType::Logic && graph.valueWidth(value) <= 64 &&
           graph.valueShape(value).empty();
}

bool cheapOperation(const Graph& graph, OperationId operation)
{
    switch (graph.opKind(operation)) {
        case op::assign: case op::sliceStatic: case op::concat:
        case op::bitNot: case op::bitAnd: case op::bitOr: case op::bitXor: case op::bitXnor:
        case op::logicNot: case op::logicAnd: case op::logicOr:
        case op::eq: case op::ne: case op::lt: case op::le: case op::gt: case op::ge:
        case op::add: case op::sub: case op::mux:
            break;
        default:
            return false;
    }
    const auto operands = graph.opOperands(operation);
    return operationEffect(graph, operation) == OpEffect::Pure && operands.size() <= 4 &&
           graph.opResults(operation).size() == 1 &&
           std::ranges::all_of(operands, [&](ValueId value) { return cheapValue(graph, value); }) &&
           cheapValue(graph, graph.opResults(operation).front());
}

template <typename Substitute>
std::pair<OperationId, ValueId> cloneProducer(Graph& graph, OperationId original, Substitute substitute)
{
    const auto copy = graph.createTemporaryOperation(graph.opKind(original));
    const auto result = graph.opResults(original).front();
    const auto replica = graph.createTemporaryValue(graph.valueLogicalType(result));
    // Grow the copy without retaining views into the graph's shared arenas.
    const auto operandCount = graph.opOperands(original).size();
    for (std::size_t i = 0; i < operandCount; ++i)
        graph.addOperand(copy, substitute(graph.opOperands(original)[i]));
    graph.addResult(copy, replica);
    const auto attributeCount = graph.opAttrRange(original).size();
    for (std::size_t i = 0; i < attributeCount; ++i) {
        const auto attr = graph.opAttrRange(original)[i];
        graph.setAttrView(copy, attr.key(), attr.value());
    }
    graph.copyOpSrcLoc(copy, graph, original);
    graph.copyValueSrcLoc(replica, graph, result);
    return {copy, replica};
}

NodeId ownerOf(const Graph& graph, const std::vector<NodeId>& owners, ValueId value)
{
    return owners[graph.valueDef(value).index];
}

bool canReceive(const Graph& graph, const Node& node)
{
    if (node.kind == NodeKind::Call || node.members.empty() || node.decodeFamily)
        return false;
    return std::ranges::all_of(node.members, [&](OperationId member) {
        const auto kind = graph.opKind(member);
        if (isWrite(kind))
            return !readAttribute<int64_t>(graph, member, simplify::writeGroupAttr);
        const auto effect = operationEffect(graph, member);
        return kind != simplify::fixedPoint && (effect == OpEffect::Pure || effect == OpEffect::ReadState);
    });
}

struct Gain {
    long double work;
    double benefit;
    double cost;
};

struct Proposal {
    const Candidate* candidate;
    bool remove;
    Gain gain;
};

enum class DuplicateStep { DuplicateProducers };

constexpr std::string_view duplicateProducerAction = "duplicateProducer";
constexpr std::string_view duplicateActions[] = {duplicateProducerAction};
constexpr AgendaStep<DuplicateStep> duplicateAgenda[] = {
    {DuplicateStep::DuplicateProducers, duplicateActions, CandidateSelection::All, AgendaStop::AfterScan},
};

Gain estimate(const DuplicateOptions& options, const Candidate& candidate,
              const Schedule& schedule, bool remove)
{
    const auto members = candidate.members;
    const auto net = candidate.destinations.size() - static_cast<std::size_t>(remove);
    double benefit = 0;
    double cost = static_cast<double>(members) * net;
    for (const auto& destination : candidate.destinations) {
        const auto affected = schedule.nodes[destination.node].members.size() + members;
        cost += static_cast<double>(options.wakeCost) * affected * destination.wakes;
        benefit += static_cast<double>(options.boundaryCost) * destination.values;
    }
    if (remove)
        benefit += static_cast<double>(options.fixedCost) +
                   static_cast<double>(options.boundaryCost) * candidate.publishedValues;
    return {static_cast<long double>(members) * net, benefit, cost};
}

double duplicateScore(const Gain& gain)
{
    return gain.benefit > gain.cost ? gain.benefit / std::max(1.0, gain.cost) : 0.0;
}

DuplicateCensus census(const Schedule& schedule)
{
    DuplicateCensus result;
    result.nodes = schedule.nodes.size();
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode)
            continue;
        ++result.publishedValues;
        result.edges += row.consumers.size();
    }
    return result;
}

void writeMembers(std::ostream& output, const Node& node)
{
    bool first = true;
    for (const auto member : node.members) {
        if (!first)
            output << ' ';
        output << member.index;
        first = false;
    }
}

void absorb(Graph& graph, Schedule& schedule, const Candidate& candidate, bool remove,
            std::ostream* decisions)
{
    const auto& source = schedule.nodes[candidate.producer];
    const auto originalNode = remove ? candidate.destinations.front().node : noNode;
    std::vector<std::pair<ValueId, ValueId>> replacements;
    replacements.reserve(source.members.size());
    for (const auto destination : candidate.destinations) {
        auto& node = schedule.nodes[destination.node];
        if (decisions) {
            writeMembers(*decisions, source);
            *decisions << ',' << remove << ',';
            writeMembers(*decisions, node);
            *decisions << ',' << destination.wakes << ','
                       << (destination.node == originalNode ? 0 : source.members.size()) << '\n';
        }
        if (destination.node == originalNode)
            continue;
        replacements.clear();
        const auto substitute = [&](ValueId value) {
            const auto match = std::ranges::find(replacements, value, &std::pair<ValueId, ValueId>::first);
            return match == replacements.end() ? value : match->second;
        };
        for (const auto original : source.members) {
            const auto result = graph.opResults(original).front();
            const auto [copy, replica] = cloneProducer(graph, original, substitute);
            replacements.emplace_back(result, replica);
            schedule.copies.push_back({original, copy, destination.node});
            schedule.cones.operations.emplace(copy, Cone::Compute);
            schedule.units.push_back(copy);
        }
        for (const auto member : node.members) {
            const auto count = graph.opOperands(member).size();
            for (std::size_t i = 0; i < count; ++i) {
                const auto oldValue = graph.opOperands(member)[i];
                const auto newValue = substitute(oldValue);
                if (newValue != oldValue)
                    graph.replaceOperand(member, i, newValue);
            }
        }
        const auto copies = std::span(schedule.copies).last(source.members.size());
        for (const auto& copy : copies)
            node.members.push_back(copy.copy);
    }
    if (remove) {
        auto& members = schedule.nodes[originalNode].members;
        members.insert(members.end(), source.members.begin(), source.members.end());
        schedule.nodes[candidate.producer].members.clear();
    }
}

} // namespace

SplitSharedMetrics splitSharedValues(Graph& graph, Schedule& schedule, std::optional<double> budget,
                                     guide::Model* model)
{
    constexpr std::size_t maxMembers = 4;
    const auto operations = graph.operations();
    SplitSharedMetrics metrics{.graphOperations = operations.size()};
    if (budget) {
        if (!std::isfinite(*budget) || *budget < 0 || *budget > 1)
            throw std::invalid_argument("Stage-two shared value splitting requires a budget in [0, 1]");
        if (!schedule.nodes.empty())
            throw std::invalid_argument("Stage-two shared value splitting requires ungrouped Compute units");
        metrics.budgetOperations = static_cast<std::size_t>(metrics.graphOperations * *budget);
    }
    if (schedule.units.empty())
        return metrics;

    struct Unit {
        std::size_t position = 0;
        std::size_t interval = 0;
        bool reader = false;
        bool producer = false;
        bool splitReader = false;
        bool copied = false;
    };
    const auto maxOp = std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<Unit> units(static_cast<std::size_t>(maxOp) + 1);
    std::size_t interval = 0;
    for (std::size_t i = 0; i < schedule.units.size(); ++i) {
        const auto operation = schedule.units[i];
        const auto kind = graph.opKind(operation);
        const auto effect = operationEffect(graph, operation);
        auto& unit = units[operation.index];
        // P-04 separates combinational components at calls and external effects.
        if (isCall(kind) || effect == OpEffect::External) {
            ++interval;
            continue;
        }
        unit.position = i;
        unit.interval = interval;
        if (isWrite(kind) || kind == dialect::grhsim::op::systemFunction || kind == simplify::fixedPoint ||
            graph.opAttrRange(operation).find(decodeFamilyAttr))
            continue;
        unit.reader = effect == OpEffect::Pure || effect == OpEffect::ReadState;
        unit.producer = effect == OpEffect::Pure && canCloneOperation(graph, operation) &&
                        graph.opResults(operation).size() == 1 &&
                        !graph.isDeclaredSymbol(graph.operationSymbol(operation));
    }
    const auto excludePhase = [&](std::span<const OperationId> members) {
        for (const auto operation : members) {
            units[operation.index].reader = false;
            units[operation.index].producer = false;
        }
    };
    excludePhase(schedule.cones.event);
    excludePhase(schedule.cones.output);
    auto protectedValues = simplify::externalPortValues(graph);
    protectedValues.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
    const auto protectedValue = [&](ValueId value) {
        return graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value) ||
               graph.isDeclaredSymbol(graph.valueSymbol(value)) || protectedValues.contains(value);
    };

    struct PlannedSplit {
        OperationId reader;
        std::array<OperationId, maxMembers> members;
        std::size_t size;
    };
    std::vector<PlannedSplit> splits;
    std::vector<OperationId> cone;
    std::vector<uint32_t> visited(units.size());
    const auto position = [&](OperationId operation) { return units[operation.index].position; };
    for (const auto root : schedule.units) {
        const auto& source = units[root.index];
        if (!source.producer)
            continue;
        const auto result = graph.opResults(root).front();
        const auto uses = graph.valueUsers(result);
        if (uses.size() < 2 || protectedValue(result))
            continue;
        std::array<OperationId, 2> readers{};
        std::size_t readerCount = 0;
        for (const auto& use : uses) {
            if (std::ranges::find(readers, use.operation) != readers.end())
                continue;
            if (readerCount == readers.size() || !units[use.operation.index].reader) {
                readerCount = 0;
                break;
            }
            readers[readerCount++] = use.operation;
        }
        if (readerCount != readers.size())
            continue;

        cone.clear();
        cone.push_back(root);
        bool sameInterval = std::ranges::all_of(readers, [&](OperationId reader) {
            return units[reader.index].interval == source.interval;
        });
        bool conflict = std::ranges::any_of(readers, [&](OperationId reader) {
            return units[reader.index].copied;
        });
        for (std::size_t i = 0; i < cone.size(); ++i) {
            const auto consumer = cone[i];
            const auto& unit = units[consumer.index];
            sameInterval &= unit.interval == source.interval;
            conflict |= unit.splitReader;
            for (const auto operand : graph.opOperands(consumer)) {
                const auto producer = graph.valueDef(operand);
                if (!units[producer.index].producer || visited[producer.index] == root.index ||
                    protectedValue(operand))
                    continue;
                if (std::ranges::all_of(graph.valueUsers(operand), [&](const ValueUser& use) {
                    return use.operation == consumer;
                })) {
                    visited[producer.index] = root.index;
                    cone.push_back(producer);
                }
            }
        }
        const auto members = cone.size();
        const std::size_t bucket = members == 1 ? 0 : members <= maxMembers ? 1 : members <= 16 ? 2 : 3;
        ++metrics.coneSizes[bucket];
        metrics.effectSafeConeSizes[bucket] += sameInterval;
        if (!sameInterval || members > maxMembers || conflict ||
            members > metrics.budgetOperations - metrics.addedOperations)
            continue;

        // Cloning another split's reader would turn its private copy back into a shared value.
        for (const auto reader : readers)
            units[reader.index].splitReader = true;
        for (const auto member : cone)
            units[member.index].copied = true;
        std::ranges::sort(cone, {}, position);
        auto& split = splits.emplace_back();
        split.reader = std::ranges::max(readers, {}, position);
        std::ranges::copy(cone, split.members.begin());
        split.size = members;
        metrics.addedOperations += members;
    }
    metrics.splitValues = splits.size();
    if (!splits.empty()) {
        std::vector<OperationId> replicas(units.size());
        for (const auto& split : splits) {
            const auto members = std::span(split.members).first(split.size);
            std::array<std::pair<ValueId, ValueId>, maxMembers> replacements;
            std::size_t replaced = 0;
            for (const auto member : members) {
                const auto result = graph.opResults(member).front();
                const auto substitute = [&](ValueId value) {
                    const auto current = std::span(replacements).first(replaced);
                    const auto found = std::ranges::find(current, value, &std::pair<ValueId, ValueId>::first);
                    return found == current.end() ? value : found->second;
                };
                const auto [copy, replica] = cloneProducer(graph, member, substitute);
                if (model)
                    guide::inheritClonedRecords(*model, member, copy, result, replica);
                replacements[replaced++] = {result, replica};
                replicas[member.index] = copy;
                schedule.cones.operations.emplace(copy, Cone::Compute);
            }
            const auto [original, replica] = replacements[replaced - 1];
            const auto operandCount = graph.opOperands(split.reader).size();
            for (std::size_t i = 0; i < operandCount; ++i)
                if (graph.opOperands(split.reader)[i] == original)
                    graph.replaceOperand(split.reader, i, replica);
        }

        // Inputs precede each original member. Inserting its clone immediately
        // afterwards keeps both cones topological and in their original interval.
        std::vector<OperationId> expanded;
        expanded.reserve(schedule.units.size() + metrics.addedOperations);
        for (const auto operation : schedule.units) {
            expanded.push_back(operation);
            if (const auto copy = replicas[operation.index])
                expanded.push_back(copy);
        }
        schedule.units = std::move(expanded);
    }
    if (budget)
        StructurePhases{graph}.record("SplitSharedValues", schedule.units);
    return metrics;
}

void duplicateGraph(Graph& graph, Schedule& schedule, const DuplicateOptions& options,
                    std::size_t threads, std::ostream* decisions, const guide::Model& model)
{
    if (!std::isfinite(options.epsilon) || options.epsilon < 0 || options.epsilon > 1 ||
        !options.maxMembers)
        throw std::invalid_argument("Stage-two duplication requires epsilon in [0, 1] and positive max-members");
    if (!schedule.compute.empty() || !schedule.copies.empty() || schedule.duplicateMetrics)
        throw std::invalid_argument("Stage-two duplication requires a fresh, unordered partition");
    const bool fixedMembership = schedule.partitionMode == PartitionMode::Pack ||
                                 schedule.partitionMode == PartitionMode::Semantic;
    schedule.epsilon = fixedMembership ? 0.0 : options.epsilon;
    if (decisions)
        *decisions << "producer_members,removed,destination_members,new_wake_sources,copied_members\n";
    // The default path preserves the previous partition and checkpoint format.
    if (!schedule.epsilon && !decisions) {
        StructurePhases{graph}.record("DuplicateProducers", schedule);
        return;
    }

    {
        Schedule boundaries;
        boundaries.nodes.swap(schedule.nodes);
        boundaries.cones.event = schedule.cones.event;
        boundaries.cones.output = schedule.cones.output;
        buildBoundaries(graph, boundaries, threads);
        schedule.duplicateMetrics.emplace().before = census(boundaries);
        schedule.nodes.swap(boundaries.nodes);
        if (!schedule.epsilon) {
            schedule.duplicateMetrics->after = schedule.duplicateMetrics->before;
            StructurePhases{graph}.record("DuplicateProducers", schedule);
            return;
        }
    }

    auto& metrics = *schedule.duplicateMetrics;
    const auto capacity = schedule.capacityLimit();
    const auto operations = graph.operations();
    const long double budget = static_cast<long double>(schedule.epsilon) * operations.size();
    const auto maxIndex = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<NodeId> owners(static_cast<std::size_t>(maxIndex) + 1, noNode);
    const auto nodeCount = schedule.nodes.size();
    for (NodeId node = 0; node < nodeCount; ++node)
        for (const auto member : schedule.nodes[node].members)
            owners[member.index] = node;
    const auto values = graph.values();
    const auto maxValue = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
    std::vector<uint8_t> visible(static_cast<std::size_t>(maxValue) + 1);
    for (const auto value : schedule.cones.visible)
        visible[value.index] = 1;

    std::vector<uint8_t> receivers(nodeCount);
    simplify::parallelFor(nodeCount, threads, [&](NodeId node) {
        receivers[node] = canReceive(graph, schedule.nodes[node]);
    });
    std::vector<Candidate> candidates(nodeCount);
    simplify::parallelFor(nodeCount, threads, [&](NodeId producer) {
        const auto& source = schedule.nodes[producer];
        const auto size = source.members.size();
        if (source.kind != NodeKind::Combinational || !source.gate.empty() || source.decodeFamily ||
            !size || size > options.maxMembers || size >= capacity ||
            !std::ranges::all_of(source.members, [&](OperationId member) {
                return cheapOperation(graph, member);
            }))
            return;
        auto& candidate = candidates[producer];
        candidate.producer = producer;
        candidate.members = size;
        WakeSources incoming{};
        std::vector<std::pair<NodeId, uint32_t>> users;
        for (const auto member : source.members) {
            for (const auto value : graph.opOperands(member))
                if (ownerOf(graph, owners, value) != producer)
                    addSource(incoming, value.index, false);
            const auto value = graph.opResults(member).front();
            candidate.phaseVisible |= visible[value.index];
            bool published = false;
            for (const auto use : graph.valueUsers(value)) {
                const auto user = owners[use.operation.index];
                if (user == noNode)
                    candidate.phaseVisible = true;
                else if (user != producer) {
                    users.emplace_back(user, value.index);
                    published = true;
                }
            }
            candidate.publishedValues += published;
        }
        // A phase may also evaluate a Compute member directly. Keep those
        // values and their operands in the original phase schedule.
        if (candidate.phaseVisible)
            return;
        std::ranges::sort(users);
        users.erase(std::unique(users.begin(), users.end()), users.end());
        for (std::size_t begin = 0; begin < users.size();) {
            const auto node = users[begin].first;
            auto end = begin + 1;
            while (end < users.size() && users[end].first == node)
                ++end;
            ++candidate.users;
            const auto& destination = schedule.nodes[node];
            if (receivers[node] && destination.members.size() <= capacity - size) {
                // Compare newly exposed inputs with independently existing
                // wakes. P's output itself is about to become local.
                WakeSources existing{};
                bool backEdge = false;
                for (const auto member : destination.members) {
                    if (isRead(graph.opKind(member)))
                        addSource(existing, stateDeclaration(graph, member).index, true);
                    for (const auto value : graph.opOperands(member)) {
                        const auto owner = ownerOf(graph, owners, value);
                        if (owner != node && owner != producer)
                            addSource(existing, value.index, false);
                    }
                }
                for (const auto member : source.members)
                    for (const auto value : graph.opOperands(member))
                        backEdge |= ownerOf(graph, owners, value) == node;
                if (!backEdge) {
                    const auto broad = std::ranges::any_of(existing, [](uint64_t lane) {
                        return std::popcount(lane) > 56;
                    });
                    const auto wakes = incoming == WakeSources{} ? 0 :
                        broad ? 256 : sourceWeight(incoming, existing);
                    candidate.destinations.push_back({node, wakes, end - begin});
                }
            }
            begin = end;
        }
        const bool remove = !candidate.phaseVisible && candidate.users == candidate.destinations.size();
        if (!remove) {
            std::erase_if(candidate.destinations, [&](const Destination& destination) {
                const auto affected = schedule.nodes[destination.node].members.size() + size;
                return static_cast<double>(options.boundaryCost) * destination.values <=
                       size + static_cast<double>(options.wakeCost) * affected * destination.wakes;
            });
        }
        const auto gain = estimate(options, candidate, schedule, remove && !candidate.destinations.empty());
        if (!candidate.destinations.empty())
            candidate.score = duplicateScore(gain);
    });

    metrics.scratchBytes = owners.capacity() * sizeof(NodeId) + visible.capacity() +
                           receivers.capacity() + candidates.capacity() * sizeof(Candidate);
    for (const auto& candidate : candidates)
        metrics.scratchBytes += candidate.destinations.capacity() * sizeof(Destination);
    std::erase_if(candidates, [](const Candidate& candidate) { return candidate.score == 0; });
    std::ranges::sort(candidates, [](const Candidate& a, const Candidate& b) {
        return a.score == b.score ? a.producer < b.producer : a.score > b.score;
    });

    // Each node participates in at most one accepted change. This keeps the
    // scored operands and capacity valid and avoids copying a copy.
    std::vector<uint8_t> touched(nodeCount);
    long double used = 0;
    const ActionContext context{schedule, model};
    const Action duplicateProducer{
        duplicateProducerAction,
        [&](const ActionContext&, const Proposal& proposal) {
            // Structural legality was checked during candidate construction.
            // Enumeration removes conflicts before recomputing the proposal.
            return !(used + proposal.gain.work > budget);
        },
        [](const ActionContext&, const Proposal& proposal) {
            return duplicateScore(proposal.gain);
        },
        [&](const Proposal& proposal) {
            const auto& candidate = *proposal.candidate;
            const bool remove = proposal.remove;
            absorb(graph, schedule, candidate, remove, decisions);
            used += proposal.gain.work;
            metrics.removedNodes += remove;
            metrics.absorbedConsumers += candidate.destinations.size();
            touched[candidate.producer] = 1;
            for (const auto& destination : candidate.destinations)
                touched[destination.node] = 1;
        },
    };
    runAgenda(std::span<const AgendaStep<DuplicateStep>>{duplicateAgenda}, [&](const auto& step) {
        runCandidates<Proposal>(step, context, duplicateProducer, [&](auto consider) {
            // Keep the initial rank even if a previous application makes
            // some destinations unavailable. Only recheck the current gain.
            for (auto& candidate : candidates) {
                if (touched[candidate.producer])
                    continue;
                std::erase_if(candidate.destinations, [&](const Destination& destination) {
                    return touched[destination.node];
                });
                if (candidate.destinations.empty())
                    continue;
                const bool remove = !candidate.phaseVisible && candidate.destinations.size() == candidate.users;
                consider({&candidate, remove, estimate(options, candidate, schedule, remove)});
            }
        });
    });
    metrics.addedOperations = schedule.copies.size();
    buildBoundaries(graph, schedule, threads);
    metrics.after = census(schedule);
    metrics.after.nodes -= metrics.removedNodes;
    schedule.boundaries.clear();
    StructurePhases{graph}.record("DuplicateProducers", schedule);
}

} // namespace wolvrix::lib::transform::partition
