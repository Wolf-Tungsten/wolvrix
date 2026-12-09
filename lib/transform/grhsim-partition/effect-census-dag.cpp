#include "effect-census.hpp"

#include "../grhsim-degree-one.hpp"
#include "core/op_definition.hpp"
#include "dialect/grhsim/ops.hpp"

#include "slang/text/Json.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <map>
#include <numeric>
#include <ranges>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace wolvrix::lib::transform::partition {
namespace {

using namespace core;
namespace sim = dialect::grhsim;
using CensusNode = uint32_t;
using EdgeMask = uint8_t;

enum EdgeKind : EdgeMask {
    data = 1,
    readBeforeWrite = 2,
    writerOrder = 4,
    effectOrder = 8,
};

constexpr std::array<std::pair<EdgeMask, std::string_view>, 4> edgeKinds{{
    {data, "data"}, {readBeforeWrite, "read_before_write"},
    {writerOrder, "writer_order"}, {effectOrder, "effect_order"},
}};

struct Arc {
    CensusNode to;
    EdgeMask kinds;
    uint32_t stateReader = kNoCensusNode;
};

struct Step {
    CensusNode from;
    Arc edge;
};

using EdgeCounts = std::array<std::size_t, edgeKinds.size()>;

void field(slang::JsonWriter& writer, std::string_view name, std::size_t value)
{
    writer.writeProperty(name);
    writer.writeValue(static_cast<uint64_t>(value));
}

void boolField(slang::JsonWriter& writer, std::string_view name, bool value)
{
    writer.writeProperty(name);
    writer.writeValue(value);
}

void countEdges(EdgeCounts& counts, EdgeMask kinds)
{
    for (std::size_t i = 0; i < edgeKinds.size(); ++i)
        counts[i] += (kinds & edgeKinds[i].first) != 0;
}

void writeEdgeCounts(slang::JsonWriter& writer, std::string_view key, const EdgeCounts& counts)
{
    writer.writeProperty(key);
    writer.startObject();
    for (std::size_t i = 0; i < edgeKinds.size(); ++i)
        field(writer, edgeKinds[i].second, counts[i]);
    writer.endObject();
}

void writeEdgeKinds(slang::JsonWriter& writer, EdgeMask kinds)
{
    writer.writeProperty("edge_kinds");
    writer.startArray();
    for (const auto& [bit, name] : edgeKinds)
        if (kinds & bit)
            writer.writeValue(name);
    writer.endArray();
}

class Dag {
public:
    explicit Dag(std::size_t nodes) : outgoing(nodes), leaders(nodes)
    {
        std::iota(leaders.begin(), leaders.end(), CensusNode{0});
    }

    void add(CensusNode from, CensusNode to, EdgeMask kinds, uint32_t reader = kNoCensusNode)
    {
        if (from == kNoCensusNode || to == kNoCensusNode)
            throw std::logic_error("Effect census dependency does not have two owners");
        if (from != to)
            outgoing[from].push_back({to, kinds, reader});
    }

    EdgeCounts coalesce()
    {
        EdgeCounts counts{};
        for (CensusNode node = 0; node < outgoing.size(); ++node) {
            coalesce(node);
            for (const auto arc : outgoing[node])
                countEdges(counts, arc.kinds);
        }
        return counts;
    }

    void coalesce(CensusNode node)
    {
        auto& arcs = outgoing[node];
        for (auto& arc : arcs)
            arc.to = owner(arc.to);
        std::ranges::sort(arcs, {}, &Arc::to);
        std::size_t retained = 0;
        for (const auto arc : arcs) {
            if (arc.to == node)
                continue;
            if (retained && arcs[retained - 1].to == arc.to) {
                auto& existing = arcs[retained - 1];
                existing.kinds |= arc.kinds;
                existing.stateReader = std::min(existing.stateReader, arc.stateReader);
            } else {
                arcs[retained++] = arc;
            }
        }
        arcs.resize(retained);
    }

    std::vector<CensusNode> topologicalOrder() const
    {
        std::vector<std::size_t> indegree(outgoing.size());
        for (const auto& arcs : outgoing)
            for (const auto arc : arcs)
                ++indegree[arc.to];
        std::vector<CensusNode> order;
        order.reserve(outgoing.size());
        for (CensusNode node = 0; node < outgoing.size(); ++node)
            if (indegree[node] == 0)
                order.push_back(node);
        for (std::size_t i = 0; i < order.size(); ++i)
            for (const auto arc : outgoing[order[i]])
                if (--indegree[arc.to] == 0)
                    order.push_back(arc.to);
        return order;
    }

    CensusNode owner(CensusNode node) const
    {
        return node == kNoCensusNode ? node : leaders[node];
    }

    void merge(CensusNode from, CensusNode into)
    {
        // Only expression nodes retire, and an effect node always stays active.
        // Incoming arcs keep their original destinations and resolve the owner at use.
        leaders[from] = into;
        auto moved = std::move(outgoing[from]);
        std::erase_if(moved, [&](Arc arc) { return owner(arc.to) == into; });
        auto& arcs = outgoing[into];
        if (moved.size() > arcs.size())
            arcs.swap(moved);
        arcs.insert(arcs.end(), moved.begin(), moved.end());
    }

    std::vector<std::vector<Arc>> outgoing;
    std::vector<CensusNode> leaders;
};

struct Frame {
    CensusNode node;
    std::size_t next = 0;
};

void writeCyclicComponents(slang::JsonWriter& writer, const Dag& dag,
                           const std::vector<CensusNode>& ordered)
{
    const auto nodes = dag.outgoing.size();
    std::vector<uint8_t> visited(nodes);
    for (const auto node : ordered)
        visited[node] = 1;
    std::vector<std::vector<CensusNode>> incoming(nodes);
    for (CensusNode from = 0; from < nodes; ++from)
        if (!visited[from])
            for (const auto arc : dag.outgoing[from])
                incoming[arc.to].push_back(from);

    std::vector<Frame> stack;
    std::vector<CensusNode> finished;
    for (CensusNode root = 0; root < nodes; ++root) {
        if (visited[root])
            continue;
        visited[root] = 1;
        stack.push_back({root});
        while (!stack.empty()) {
            auto& frame = stack.back();
            const auto& arcs = dag.outgoing[frame.node];
            if (frame.next == arcs.size()) {
                finished.push_back(frame.node);
                stack.pop_back();
            } else if (const auto child = arcs[frame.next++].to; !visited[child]) {
                visited[child] = 1;
                stack.push_back({child});
            }
        }
    }

    struct Counts {
        std::size_t components = 0, nodes = 0, largest = 0;
        EdgeCounts edges{};
    };
    std::map<EdgeMask, Counts> categories;
    std::vector<CensusNode> components(nodes, kNoCensusNode), members;
    std::size_t cyclicNodes = 0, cyclicComponents = 0;
    for (auto it = finished.rbegin(); it != finished.rend(); ++it) {
        const auto root = *it;
        if (components[root] != kNoCensusNode)
            continue;
        members.assign(1, root);
        components[root] = root;
        for (std::size_t i = 0; i < members.size(); ++i) {
            for (const auto predecessor : incoming[members[i]]) {
                if (components[predecessor] != kNoCensusNode)
                    continue;
                components[predecessor] = root;
                members.push_back(predecessor);
            }
        }
        if (members.size() == 1)
            continue;
        EdgeMask kinds = 0;
        EdgeCounts edges{};
        for (const auto member : members) {
            for (const auto arc : dag.outgoing[member]) {
                if (components[arc.to] != root)
                    continue;
                kinds |= arc.kinds;
                countEdges(edges, arc.kinds);
            }
        }
        auto& counts = categories[kinds];
        ++counts.components;
        counts.nodes += members.size();
        counts.largest = std::max(counts.largest, members.size());
        for (std::size_t i = 0; i < edges.size(); ++i)
            counts.edges[i] += edges[i];
        ++cyclicComponents;
        cyclicNodes += members.size();
    }
    field(writer, "cyclic_components", cyclicComponents);
    field(writer, "cyclic_nodes", cyclicNodes);
    writer.writeProperty("cycle_categories");
    writer.startArray();
    for (const auto& [kinds, counts] : categories) {
        writer.startObject();
        writeEdgeKinds(writer, kinds);
        field(writer, "components", counts.components);
        field(writer, "nodes", counts.nodes);
        field(writer, "largest_component", counts.largest);
        writeEdgeCounts(writer, "edge_counts", counts.edges);
        writer.endObject();
    }
    writer.endArray();
}

class Reachability {
public:
    explicit Reachability(const Dag& dag)
        : dag_(dag), reachEpoch_(dag.outgoing.size()), visitEpoch_(dag.outgoing.size()),
          reached_(dag.outgoing.size()) {}

    void beginTarget(CensusNode target)
    {
        target_ = target;
        ++targetEpoch_;
        record(target, true);
    }

    EdgeMask alternatePath(CensusNode source, std::vector<Step>* witness)
    {
        // Replacing source -> target with a single node can only create a
        // cycle if a path from source to target survives outside that edge.
        Arc first{kNoCensusNode, 0};
        for (const auto raw : dag_.outgoing[source]) {
            const auto arc = resolve(raw);
            if (arc.to != source && arc.to != target_ && reachesTarget(arc.to)) {
                first = arc;
                break;
            }
        }
        if (first.to == kNoCensusNode)
            return 0;

        // Count a cycle under read-before-write if any alternate path has
        // such an edge. Walk only successors that can reach the target.
        ++searchEpoch_;
        pathStack_.assign(1, {source});
        pathEdges_.clear();
        visitEpoch_[source] = searchEpoch_;
        while (!pathStack_.empty()) {
            auto& frame = pathStack_.back();
            const auto& arcs = dag_.outgoing[frame.node];
            if (frame.next == arcs.size()) {
                pathStack_.pop_back();
                if (!pathEdges_.empty())
                    pathEdges_.pop_back();
                continue;
            }
            const auto arc = resolve(arcs[frame.next++]);
            if (arc.to == frame.node || (frame.node == source && arc.to == target_) ||
                !reachesTarget(arc.to))
                continue;
            if (arc.kinds & readBeforeWrite) {
                if (witness) {
                    *witness = pathEdges_;
                    witness->push_back({frame.node, arc});
                    finishWitness(arc.to, *witness);
                }
                return readBeforeWrite;
            }
            if (arc.to != target_ && visitEpoch_[arc.to] != searchEpoch_) {
                visitEpoch_[arc.to] = searchEpoch_;
                pathEdges_.push_back({frame.node, arc});
                pathStack_.push_back({arc.to});
            }
        }
        if (witness) {
            witness->push_back({source, first});
            finishWitness(first.to, *witness);
        }
        return data; // A nonempty alternate path without a read-before-write edge.
    }

private:
    Arc resolve(Arc edge) const
    {
        edge.to = dag_.owner(edge.to);
        return edge;
    }

    void record(CensusNode node, bool reached)
    {
        reachEpoch_[node] = targetEpoch_;
        reached_[node] = reached;
    }

    bool reachesTarget(CensusNode root)
    {
        if (reachEpoch_[root] == targetEpoch_)
            return reached_[root];

        // Reachability to the current target is invariant for every node
        // that stays active while previous candidates merge into the target.
        reachStack_.assign(1, {root});
        while (!reachStack_.empty()) {
            auto& frame = reachStack_.back();
            const auto& arcs = dag_.outgoing[frame.node];
            if (frame.next == arcs.size()) {
                record(frame.node, false);
                reachStack_.pop_back();
                continue;
            }
            const auto child = dag_.owner(arcs[frame.next++].to);
            if (child == frame.node)
                continue;
            if (reachEpoch_[child] != targetEpoch_) {
                reachStack_.push_back({child});
            } else if (!reached_[child]) {
                continue;
            } else {
                for (const auto& ancestor : reachStack_)
                    record(ancestor.node, true);
                return true;
            }
        }
        return false;
    }

    void finishWitness(CensusNode node, std::vector<Step>& path)
    {
        while (node != target_) {
            const auto& arcs = dag_.outgoing[node];
            const auto it = std::ranges::find_if(arcs, [&](Arc arc) {
                const auto child = dag_.owner(arc.to);
                return child != node && reachesTarget(child);
            });
            if (it == arcs.end())
                throw std::logic_error("Missing path in effect census reachability");
            const auto edge = resolve(*it);
            path.push_back({node, edge});
            node = edge.to;
        }
    }

    const Dag& dag_;
    CensusNode target_ = kNoCensusNode;
    std::size_t targetEpoch_ = 0, searchEpoch_ = 0;
    std::vector<std::size_t> reachEpoch_, visitEpoch_;
    std::vector<uint8_t> reached_;
    std::vector<Frame> reachStack_, pathStack_;
    std::vector<Step> pathEdges_;
};

struct GateLess {
    bool operator()(const Gate& left, const Gate& right) const
    {
        return std::ranges::lexicographical_compare(left, right, {}, &OperationId::index, &OperationId::index);
    }
};

class NodeEvents {
public:
    explicit NodeEvents(const EventAnalysis& analysis)
    {
        for (EventId id = 0; id < analysis.eventCount(); ++id) {
            const auto& event = analysis.event(id);
            events_.push_back(event);
            if (event.kind == EventKind::Gate)
                gates_.emplace(event.detectors, id);
            else if (event.kind == EventKind::Top)
                top = id;
            else
                empty = id;
        }
    }

    EventId join(EventId left, EventId right)
    {
        if (left == right || right == empty || left == top)
            return left;
        if (left == empty || right == top)
            return right;
        if (right < left)
            std::swap(left, right);
        const auto key = (uint64_t{left} << 32) | right;
        if (const auto found = joins_.find(key); found != joins_.end())
            return found->second;
        Gate merged;
        std::ranges::set_union(events_[left].detectors, events_[right].detectors,
                               std::back_inserter(merged), {}, &OperationId::index, &OperationId::index);
        const auto [entry, inserted] = gates_.try_emplace(merged, static_cast<EventId>(events_.size()));
        if (inserted)
            events_.push_back({EventKind::Gate, std::move(merged)});
        joins_.emplace(key, entry->second);
        return entry->second;
    }

    bool contains(EventId superset, EventId subset) const
    {
        return superset == subset || eventContains(events_[superset], events_[subset]);
    }

    EventId empty = 0, top = 0;

private:
    std::vector<Event> events_;
    std::map<Gate, EventId, GateLess> gates_;
    std::unordered_map<uint64_t, EventId> joins_;
};

struct Candidate {
    CensusNode expression;
    OperationId writer;
    ValueId value;
};

struct ValueCounts {
    std::size_t crossNode = 0;
    std::size_t internalized = 0;
    std::size_t localEffectReader = 0;
    std::size_t stillPublishedToPhase = 0;
};

ValueCounts countValues(const Graph& graph, const Cones& cones, const EventAnalysis& analysis,
                        const Dag& dag, const std::vector<CensusNode>& owners,
                        std::vector<ValueId>& crossValues, std::size_t effectCount)
{
    std::ranges::sort(crossValues, {}, &ValueId::index);
    crossValues.erase(std::ranges::unique(crossValues).begin(), crossValues.end());
    ValueCounts counts;
    counts.crossNode = crossValues.size();
    const std::unordered_set<ValueId, ValueIdHash> visible(cones.visible.begin(), cones.visible.end());
    for (const auto value : crossValues) {
        const auto source = owners[graph.valueDef(value).index];
        const auto merged = dag.owner(source);
        bool cross = false, localEffect = false;
        for (const auto& use : graph.valueUsers(value)) {
            if (!analysis.isComputeUse(use.operation, use.operandIndex))
                continue;
            const auto reader = owners[use.operation.index];
            if (reader == kNoCensusNode)
                continue;
            if (dag.owner(reader) != merged)
                cross = true;
            else if (reader < effectCount)
                localEffect = true;
        }
        counts.localEffectReader += localEffect;
        if (!cross && localEffect) {
            ++counts.internalized;
            counts.stillPublishedToPhase += visible.contains(value);
        }
    }
    return counts;
}

struct Example {
    CensusNode effect;
    Candidate candidate;
    EdgeMask reason;
    std::vector<Step> path;
};

void writeExamples(slang::JsonWriter& writer, std::string_view name, const Graph& graph,
                   const std::vector<Example>& examples, const std::vector<OperationId>& representatives,
                   const std::vector<OperationId>& readExamples,
                   const std::vector<OperationId>& stateReaders, const EffectAggregation& aggregation)
{
    writer.writeProperty(name);
    writer.startArray();
    for (const auto& example : examples) {
        writer.startObject();
        field(writer, "effect_node", example.effect);
        field(writer, "expression_node", example.candidate.expression);
        writer.writeProperty("value");
        writer.writeValue(graph.valueDisplayName(example.candidate.value));
        writer.writeProperty("value_producer");
        writeCensusOperation(writer, graph, graph.valueDef(example.candidate.value));
        writer.writeProperty("writer");
        writeCensusOperation(writer, graph, example.candidate.writer);
        if (const auto read = readExamples[example.candidate.expression]) {
            writer.writeProperty("expression_state_reader");
            writeCensusOperation(writer, graph, read);
        }
        if (example.reason) {
            writer.writeProperty("reason");
            writer.writeValue(std::string_view(example.reason == readBeforeWrite ? "read_before_write" : "other"));
            field(writer, "path_length", example.path.size());
            writer.writeProperty("alternate_path");
            writer.startArray();
            for (const auto& [from, edge] : example.path | std::views::take(16)) {
                writer.startObject();
                field(writer, "from_node", from);
                field(writer, "to_node", edge.to);
                writeEdgeKinds(writer, edge.kinds);
                writer.writeProperty("from");
                writeCensusOperation(writer, graph, representatives[from]);
                if (edge.stateReader != kNoCensusNode) {
                    const auto read = stateReaders[edge.stateReader];
                    writer.writeProperty("state_reader");
                    writeCensusOperation(writer, graph, read);
                    const auto state = stateDeclaration(graph, read);
                    const auto& effects = aggregation.nodes[edge.to].effects;
                    const auto port = std::ranges::find_if(effects, [&](OperationId op) {
                        return stateDeclaration(graph, op) == state;
                    });
                    if (port != effects.end()) {
                        writer.writeProperty("state_writer");
                        writeCensusOperation(writer, graph, *port);
                    }
                }
                writer.writeProperty("to");
                writeCensusOperation(writer, graph, representatives[edge.to]);
                writer.endObject();
            }
            writer.endArray();
        }
        writer.endObject();
    }
    writer.endArray();
}

} // namespace

std::vector<uint32_t> writeEffectDag(slang::JsonWriter& writer, const Graph& graph, const Cones& cones,
                                     const EventAnalysis& analysis, const EffectAggregation& aggregation,
                                     std::span<const uint32_t> semanticOwnerByOp)
{
    const auto effectCount = aggregation.nodes.size();
    auto owners = aggregation.ownerByOp;
    std::vector<OperationId> representatives;
    representatives.reserve(effectCount);
    for (const auto& effect : aggregation.nodes)
        representatives.push_back(effect.effects.front());

    // Effects are assigned by A2. Preserve the semantic owner's identity
    // among the live operations left over, even if the old root is absorbed.
    std::vector<CensusNode> nodesBySemanticOwner(owners.size(), kNoCensusNode);
    const auto operations = graph.operations();
    for (const auto operation : operations) {
        if (owners[operation.index] != kNoCensusNode)
            continue;
        const auto* events = analysis.find(operation);
        if (!events || analysis.event(events->userEvent).kind == EventKind::Empty)
            continue;
        const auto semanticOwner = semanticOwnerByOp[operation.index];
        if (semanticOwner == kNoCensusNode || semanticOwner >= owners.size())
            throw std::logic_error("Missing semantic owner for " + graph.operationDisplayName(operation));
        auto& owner = nodesBySemanticOwner[semanticOwner];
        if (owner == kNoCensusNode) {
            if (representatives.size() >= kNoCensusNode)
                throw std::length_error("Too many nodes in effect census");
            owner = static_cast<CensusNode>(representatives.size());
            representatives.push_back(operation);
        } else if (semanticOwner == operation.index) {
            representatives[owner] = operation;
        }
        owners[operation.index] = owner;
    }
    const auto nodeCount = representatives.size();
    auto dag = Dag(nodeCount);
    const auto opOwner = [&](OperationId operation) {
        return operation ? owners[operation.index] : kNoCensusNode;
    };

    std::unordered_map<OperationId, std::vector<CensusNode>, OperationIdHash> writersByState;
    std::size_t writeEffectCount = 0;
    for (CensusNode effect = 0; effect < effectCount; ++effect) {
        bool writes = false;
        for (const auto operation : aggregation.nodes[effect].effects) {
            if (!isWrite(graph.opKind(operation)))
                continue;
            writes = true;
            auto& stateWriters = writersByState[stateDeclaration(graph, operation)];
            if (stateWriters.empty() || stateWriters.back() != effect)
                stateWriters.push_back(effect);
        }
        writeEffectCount += writes;
    }

    std::vector<std::vector<Candidate>> candidates(effectCount);
    std::vector<OperationId> readExamples(nodeCount);
    std::vector<OperationId> stateReaders;
    std::vector<ValueId> crossValues;
    for (const auto operation : operations) {
        const auto node = opOwner(operation);
        if (node == kNoCensusNode)
            continue;
        const auto kind = graph.opKind(operation);
        if (isRead(kind)) {
            if (!readExamples[node])
                readExamples[node] = operation;
            const auto it = writersByState.find(stateDeclaration(graph, operation));
            if (it != writersByState.end()) {
                const auto readerIndex = static_cast<uint32_t>(stateReaders.size());
                stateReaders.push_back(operation);
                for (const auto effect : it->second)
                    dag.add(node, effect, readBeforeWrite, readerIndex);
            }
        }
        const auto operands = graph.opOperands(operation);
        const bool write = isWrite(kind);
        const std::size_t firstWriteOperand = kind == sim::op::latchWritePort ? 0 : 1;
        for (std::size_t i = 0; i < operands.size(); ++i) {
            if (!analysis.isComputeUse(operation, i))
                continue;
            const auto value = operands[i];
            const auto producer = opOwner(graph.valueDef(value));
            if (producer == kNoCensusNode || producer == node)
                continue;
            dag.add(producer, node, data);
            if (producer >= effectCount && node < effectCount) {
                crossValues.push_back(value);
                if (write && i >= firstWriteOperand)
                    candidates[node].push_back({producer, operation, value});
            }
        }
    }
    for (const auto& [before, after] : aggregation.writerOrder)
        dag.add(opOwner(before), opOwner(after), writerOrder);
    for (const auto& [before, after] : aggregation.callOrder)
        dag.add(opOwner(before), opOwner(after), effectOrder);

    const auto counts = dag.coalesce();
    const auto order = dag.topologicalOrder();
    const bool acyclic = order.size() == nodeCount;
    writer.writeProperty("dag");
    writer.startObject();
    boolField(writer, "acyclic", acyclic);
    field(writer, "nodes", nodeCount);
    field(writer, "effect_nodes", effectCount);
    field(writer, "expression_nodes", nodeCount - effectCount);
    writeEdgeCounts(writer, "edge_counts", counts);
    if (!acyclic)
        writeCyclicComponents(writer, dag, order);
    writer.endObject();

    std::size_t considered = 0, mergedEffects = 0, mergedExpressions = 0, alreadyMerged = 0;
    std::size_t rejectedRule2 = 0, rejectedReadBeforeWrite = 0, rejectedOther = 0;
    std::vector<Example> acceptedExamples, rejectedExamples;
    if (acyclic) {
        NodeEvents events(analysis);
        std::vector<EventId> nodeEvents(nodeCount, events.empty);
        for (CensusNode node = 0; node < effectCount; ++node)
            nodeEvents[node] = aggregation.nodes[node].event;
        for (const auto value : cones.visible) {
            const auto producer = opOwner(graph.valueDef(value));
            if (producer != kNoCensusNode && producer >= effectCount)
                nodeEvents[producer] = events.top;
        }
        std::vector<std::size_t> rank(nodeCount);
        for (std::size_t i = 0; i < order.size(); ++i)
            rank[order[i]] = i;
        degree_one::visit(order, true, [&](CensusNode node) {
            if (node < effectCount)
                return;
            for (const auto arc : dag.outgoing[node])
                if (arc.kinds & data)
                    nodeEvents[node] = events.join(nodeEvents[node], nodeEvents[arc.to]);
        });
        Reachability reachability(dag);
        degree_one::visit(order, true, [&](CensusNode effect) {
            if (effect >= effectCount || candidates[effect].empty())
                return;
            auto& inputs = candidates[effect];
            std::ranges::sort(inputs, [&](const Candidate& left, const Candidate& right) {
                if (left.expression != right.expression)
                    return rank[left.expression] > rank[right.expression];
                return std::pair{left.writer.index, left.value.index} <
                       std::pair{right.writer.index, right.value.index};
            });
            inputs.erase(std::ranges::unique(inputs, {}, &Candidate::expression).begin(), inputs.end());
            reachability.beginTarget(effect);
            bool mergedAny = false;
            for (const auto& candidate : inputs) {
                ++considered;
                const auto source = candidate.expression;
                if (dag.owner(source) != source) {
                    ++alreadyMerged;
                    continue;
                }
                // The target is already a Data reader, so passing rule 2
                // makes the two events equal without widening upstream.
                if (!events.contains(nodeEvents[effect], nodeEvents[source])) {
                    ++rejectedRule2;
                    continue;
                }
                std::vector<Step> path;
                if (const auto reason = reachability.alternatePath(source, rejectedExamples.size() < 2 ?
                                                                        &path : nullptr)) {
                    if (rejectedExamples.size() < 2)
                        rejectedExamples.push_back({effect, candidate, reason, std::move(path)});
                    rejectedReadBeforeWrite += reason == readBeforeWrite;
                    rejectedOther += reason != readBeforeWrite;
                    continue;
                }
                Example example{effect, candidate, 0, {}};
                if (acceptedExamples.size() < 2) {
                    acceptedExamples.push_back(example);
                } else if (readExamples[source]) {
                    const auto replace = std::ranges::find_if(acceptedExamples, [&](const Example& saved) {
                        return !readExamples[saved.candidate.expression];
                    });
                    if (replace != acceptedExamples.end())
                        *replace = example;
                }
                if (!readExamples[effect])
                    readExamples[effect] = readExamples[source];
                dag.merge(source, effect);
                ++mergedExpressions;
                mergedAny = true;
            }
            if (mergedAny) {
                dag.coalesce(effect);
                ++mergedEffects;
            }
        });
    }

    const auto values = countValues(graph, cones, analysis, dag, owners, crossValues, effectCount);
    writer.writeProperty("contraction");
    writer.startObject();
    boolField(writer, "attempted", acyclic);
    field(writer, "write_effect_nodes", writeEffectCount);
    field(writer, "candidates", considered);
    field(writer, "already_merged", alreadyMerged);
    field(writer, "accepted_effect_nodes", mergedEffects);
    field(writer, "accepted_expression_nodes", mergedExpressions);
    field(writer, "rejected_rule2", rejectedRule2);
    field(writer, "rejected_rule3_read_before_write", rejectedReadBeforeWrite);
    field(writer, "rejected_rule3_other", rejectedOther);
    field(writer, "cross_node_values", values.crossNode);
    field(writer, "values_with_local_effect_reader", values.localEffectReader);
    field(writer, "internalized_values", values.internalized);
    field(writer, "internalized_values_still_published_to_phase", values.stillPublishedToPhase);
    writeExamples(writer, "accepted_examples", graph, acceptedExamples, representatives, readExamples,
                  stateReaders, aggregation);
    writeExamples(writer, "cycle_rejected_examples", graph, rejectedExamples, representatives, readExamples,
                  stateReaders, aggregation);
    writer.endObject();
    for (auto& owner : owners)
        owner = dag.owner(owner);
    return owners;
}

} // namespace wolvrix::lib::transform::partition
