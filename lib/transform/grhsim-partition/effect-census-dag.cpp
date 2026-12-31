#include "static-predef.hpp"
#include "core/generation_options.hpp"
#include "effect-census.hpp"
#include "event-packing-cost.hpp"
#include "event-semantic-nodes.hpp"
#include "shape-decisions.hpp"
#include "state-cut.hpp"
#include "../grhsim-simplify/local-rules.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "../grhsim-degree-one.hpp"
#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/size.hpp"

#include "slang/text/Json.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <map>
#include <numeric>
#include <queue>
#include <ranges>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if defined(__linux__) || defined(__APPLE__)
#include <sys/resource.h>
#endif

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
    pureData = 16,
};

constexpr std::array<std::pair<EdgeMask, std::string_view>, 4> edgeKinds{{
    {data, "data"}, {readBeforeWrite, "read_before_write"},
    {writerOrder, "writer_order"}, {effectOrder, "effect_order"},
}};

using Arc = EffectArc;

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

template <typename Visit>
void visitCyclicComponents(const Dag& dag, std::span<const CensusNode> ordered, Visit visit)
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

    std::vector<CensusNode> components(nodes, kNoCensusNode), members;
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
        if (members.size() > 1 && !visit(root, members, components))
            return;
    }
}

void writeCyclicComponents(slang::JsonWriter& writer, const Dag& dag,
                           const std::vector<CensusNode>& ordered)
{
    struct Counts {
        std::size_t components = 0, nodes = 0, largest = 0;
        EdgeCounts edges{};
    };
    std::map<EdgeMask, Counts> categories;
    std::size_t cyclicNodes = 0, cyclicComponents = 0;
    visitCyclicComponents(dag, ordered, [&](auto root, const auto& members, const auto& components) {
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
        return true;
    });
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
        const auto joined = intern({EventKind::Gate, std::move(merged)});
        joins_.emplace(key, joined);
        return joined;
    }

    EventId intern(const Event& event)
    {
        if (event.kind == EventKind::Top) return top;
        if (event.kind == EventKind::Empty) return empty;
        const auto [entry, inserted] = gates_.try_emplace(event.detectors, static_cast<EventId>(events_.size()));
        if (inserted)
            events_.push_back(event);
        return entry->second;
    }

    bool contains(EventId superset, EventId subset) const
    {
        return superset == subset || eventContains(events_[superset], events_[subset]);
    }

    const Event& event(EventId id) const { return events_[id]; }
    std::span<const Event> domains() const noexcept { return events_; }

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

struct DagEvidence {
    DagEvidence(std::size_t effects, std::size_t nodes) : candidates(effects), readExamples(nodes) {}

    std::vector<std::vector<Candidate>> candidates;
    std::vector<OperationId> readExamples;
    std::vector<OperationId> stateReaders;
    std::vector<ValueId> crossValues;
    std::size_t writeEffectCount = 0;
};

void addDagEdges(Dag& dag, const Graph& graph, const EventAnalysis& analysis,
                 const EffectAggregation& aggregation, std::span<const CensusNode> owners,
                 DagEvidence* evidence, bool trackPureData, const StateCut* cut)
{
    const auto opOwner = [&](OperationId operation) {
        return operation ? owners[operation.index] : kNoCensusNode;
    };

    slang::flat_hash_map<OperationId, std::vector<CensusNode>, OperationIdHash> writersByState;
    for (CensusNode effect = 0; effect < aggregation.nodes.size(); ++effect) {
        bool writes = false;
        for (const auto operation : aggregation.nodes[effect].effects) {
            if (!isWrite(graph.opKind(operation)))
                continue;
            writes = true;
            auto& stateWriters = writersByState[stateDeclaration(graph, operation)];
            if (stateWriters.empty() || stateWriters.back() != effect)
                stateWriters.push_back(effect);
        }
        if (evidence)
            evidence->writeEffectCount += writes;
    }

    const auto addOperation = [&](OperationId operation) {
        const auto node = opOwner(operation);
        if (node == kNoCensusNode) return;
        const auto kind = graph.opKind(operation);
        if (isRead(kind)) {
            if (evidence && !evidence->readExamples[node])
                evidence->readExamples[node] = operation;
            const auto it = writersByState.find(stateDeclaration(graph, operation));
            if (it != writersByState.end()) {
                auto readerIndex = kNoCensusNode;
                if (evidence) {
                    readerIndex = static_cast<uint32_t>(evidence->stateReaders.size());
                    evidence->stateReaders.push_back(operation);
                }
                for (const auto effect : it->second)
                    if (!cut || cut->operation[operation.index] ==
                        cut->operation[aggregation.nodes[effect].effects.front().index])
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
            const auto producerOp = graph.valueDef(value);
            const auto producer = opOwner(producerOp);
            if (producer == kNoCensusNode || producer == node)
                continue;
            const bool pure = trackPureData && analysis.find(producerOp)->selfEvent == emptyEvent;
            dag.add(producer, node, pure ? data | pureData : data);
            if (evidence && producer >= aggregation.nodes.size() && node < aggregation.nodes.size()) {
                evidence->crossValues.push_back(value);
                if (write && i >= firstWriteOperand)
                    evidence->candidates[node].push_back({producer, operation, value});
            }
        }
    };
    for (auto op : graph.operations()) addOperation(op);
    for (const auto& [before, after] : aggregation.writerOrder)
        dag.add(opOwner(before), opOwner(after), writerOrder);
    for (const auto& [before, after] : aggregation.callOrder)
        dag.add(opOwner(before), opOwner(after), effectOrder);
}

Dag buildDag(const Graph& graph, const EventAnalysis& analysis, const EffectAggregation& aggregation,
             std::span<const CensusNode> owners, std::size_t nodeCount, DagEvidence* evidence = nullptr,
             bool trackPureData = false, const StateCut* cut = nullptr)
{
    auto dag = Dag(nodeCount);
    addDagEdges(dag, graph, analysis, aggregation, owners, evidence, trackPureData, cut);
    return dag;
}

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

using WriterGroups = std::map<uint32_t, std::vector<OperationId>>;

auto writerKey(const Graph& graph, OperationId op)
{
    return std::pair{readAttribute<int64_t>(graph, op, "writerOrder").value(), op.index};
}

WriterGroups collectWriterGroups(const Graph& graph, const Schedule& schedule)
{
    WriterGroups groups;
    for (const auto op : schedule.units)
        if (isWrite(graph.opKind(op)))
            groups[stateDeclaration(graph, op).index].push_back(op);
    for (auto& [state, writes] : groups)
        std::ranges::sort(writes, {}, [&](OperationId op) { return writerKey(graph, op); });
    return groups;
}

std::vector<std::vector<OperationId>> extendNba(const Graph& graph, const Dag& dag,
                                               std::span<const CensusNode> ordered,
                                               std::span<const CensusNode> owners,
                                               const WriterGroups& writers,
                                               const std::vector<OperationId>& nba)
{
    // Mark all cyclic nodes before scanning the writer groups once. A state
    // can touch several components but must extend its suffix only once.
    std::vector<uint8_t> cyclic(dag.outgoing.size());
    std::size_t cycleCount = 0;
    visitCyclicComponents(dag, ordered, [&](auto, const auto& members, const auto&) {
        ++cycleCount;
        for (const auto node : members)
            cyclic[node] = 1;
        return true;
    });
    std::vector<std::vector<OperationId>> candidates;
    std::vector<OperationId> batch;
    for (const auto& [state, ports] : writers) {
        OperationId last;
        bool touchesCycle = false;
        for (const auto op : ports) {
            const auto node = owners[op.index];
            if (node == kNoCensusNode)
                break;
            last = op;
            touchesCycle |= cyclic[node] != 0;
        }
        if (touchesCycle) {
            auto& next = candidates.emplace_back(nba);
            next.insert(std::ranges::lower_bound(next, last.index, {}, &OperationId::index), last);
            batch.push_back(last);
        }
    }
    if (cycleCount > 1 && batch.size() > 1) {
        batch.insert(batch.end(), nba.begin(), nba.end());
        std::ranges::sort(batch, {}, &OperationId::index);
        candidates.push_back(std::move(batch));
    }
    if (candidates.empty() && nba.empty())
        throw std::invalid_argument("Event partition dependency cycle has no writer in " + graph.symbol());
    return candidates;
}

std::vector<EventId> collectNodeEvents(const Graph& graph, const Schedule& schedule,
                                      EventAnalysis& analysis, const EffectAggregation& aggregation,
                                      const EventNodeOwnership& ownership, const Dag& dag,
                                      std::span<const CensusNode> order, std::span<const OperationId> nba)
{
    const auto effectCount = aggregation.nodes.size();
    std::vector<EventId> events(dag.outgoing.size(), emptyEvent);
    for (CensusNode node = 0; node < effectCount; ++node)
        events[node] = aggregation.nodes[node].event;
    // Cones::visible contains Compute publications used by Event or Output.
    for (const auto value : schedule.cones.visible) {
        const auto producer = graph.valueDef(value);
        if (producer && !isOutputPhaseRecomputable(schedule.cones, producer)) {
            const auto node = ownership.ownerByOp[producer.index];
            if (node != kNoCensusNode && node >= effectCount)
                events[node] = topEvent;
        }
    }
    std::vector<std::pair<std::size_t, EventId>> nbaDemand;
    for (const auto op : nba) {
        for (const auto value : graph.opOperands(op)) {
            const auto producer = graph.valueDef(value);
            if (!producer)
                continue;
            const auto source = ownership.ownerByOp[producer.index];
            if (source != kNoCensusNode && source >= effectCount)
                nbaDemand.emplace_back(source, analysis.find(op)->selfEvent);
        }
    }
    analysis.joinEvents(nbaDemand, events);

    std::vector<std::vector<NodeId>> consumers(dag.outgoing.size());
    std::vector<NodeId> pureReverseOrder;
    for (const auto node : order | std::views::reverse) {
        if (node < effectCount)
            continue;
        pureReverseOrder.push_back(node);
        for (const auto arc : dag.outgoing[node])
            if (arc.kinds & data)
                consumers[node].push_back(arc.to);
    }
    analysis.propagateEvents(pureReverseOrder, events, consumers);
    return events;
}

std::vector<EventId> collectExternalDemands(const Graph& graph, const Schedule& schedule,
                                            const EventAnalysis& analysis,
                                            const EventNodeOwnership& ownership, NodeEvents& sets,
                                            std::span<const OperationId> nba)
{
    std::vector<EventId> demands(ownership.representatives.size(), emptyEvent);
    const auto add = [&](ValueId value, EventId demand) {
        const auto producer = graph.valueDef(value);
        if (!producer)
            return;
        const auto node = ownership.ownerByOp[producer.index];
        if (node != kNoCensusNode && analysis.find(producer)->selfEvent == emptyEvent)
            demands[node] = sets.join(demands[node], demand);
    };
    for (const auto value : schedule.cones.visible)
        if (!isOutputPhaseRecomputable(schedule.cones, graph.valueDef(value)))
            add(value, topEvent);
    for (const auto operation : graph.operations()) {
        const auto operands = graph.opOperands(operation);
        for (std::size_t i = 0; i < operands.size(); ++i)
            if (analysis.outsideUserReasons(operation, i))
                add(operands[i], topEvent);
    }
    for (const auto op : nba)
        for (const auto value : graph.opOperands(op))
            add(value, analysis.find(op)->selfEvent);
    return demands;
}

constexpr std::size_t eventContractionCycleBudget = 256;

std::size_t processPeakRssKiB()
{
#if defined(__linux__) || defined(__APPLE__)
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
#if defined(__APPLE__)
        return static_cast<std::size_t>(usage.ru_maxrss) / 1024;
#else
        return static_cast<std::size_t>(usage.ru_maxrss);
#endif
    }
#endif
    return 0;
}

struct ClusterLinks {
    std::unordered_map<CensusNode, EdgeMask> outgoing;
    std::unordered_map<CensusNode, EdgeMask> incoming;
};

LocalValues phasePublications(const Graph& graph, const Schedule& schedule, std::span<const OperationId> nba)
{
    LocalValues values(schedule.cones.visible.begin(), schedule.cones.visible.end());
    for (const auto op : nba)
        for (const auto value : graph.opOperands(op))
            values.insert(value);
    return values;
}

// Hash independent streams in member order. A collision can affect locality
// only: eligibility always comes from the full dependency graph.
struct BoxShape {
    uint64_t reads = 0, pure = 0, writes = 0;
    uint32_t families = 0, nonWriteCount = 0, writeCount = 0;

    static void mix(uint64_t& hash, uint64_t item) {
        hash = (hash ^ item) * 1099511628211ULL;
    }
    void append(const Graph& graph, OperationId op) {
        const auto kind = graph.opKind(op);
        const bool read = isRead(kind), write = isWrite(kind);
        auto& hash = read ? reads : write ? writes : pure;
        ++(write ? writeCount : nonWriteCount);
        mix(hash, static_cast<uint32_t>(kind));
        mix(hash, graph.opOperands(op).size());
        for (const auto value : graph.opResults(op)) {
            mix(hash, graph.valueWidth(value));
            mix(hash, graph.valueSigned(value));
        }
        if (read || write) {
            const auto type = dialect::grh::stateLogicalType(graph, stateDeclaration(graph, op));
            mix(hash, type.width);
            mix(hash, type.shape.size());
        }
    }
    uint64_t signature(EventId domain) const {
        uint64_t hash = domain;
        mix(hash, families);
        mix(hash, nonWriteCount);
        mix(hash, writeCount);
        mix(hash, reads);
        mix(hash, pure);
        mix(hash, writes);
        return hash;
    }
};

void orderSimilarBoxes(const Graph& graph, const Schedule& schedule, const EventNodeOwnership& ownership,
                       Dag& dag, std::span<const EventId> events, std::vector<CensusNode>& order)
{
    // B3 remaps destinations but outgoing arcs still live on the old clusters.
    const auto count = dag.leaders.size();
    for (CensusNode node = 0; node < count; ++node)
        if (dag.owner(node) != node && !dag.outgoing[node].empty()) dag.merge(node, dag.owner(node));
    std::vector<BoxShape> shapes(count);
    for (CensusNode node = 0; node < ownership.decodeFamilyByNode.size(); ++node)
        if (ownership.decodeFamilyByNode[node] != kNoCensusNode) ++shapes[dag.owner(node)].families;
    for (const auto op : schedule.units) {
        const auto box = dag.owner(ownership.ownerByOp[op.index]);
        if (box != kNoCensusNode) shapes[box].append(graph, op);
    }
    using Rank = std::pair<uint32_t, CensusNode>;
    using Key = std::pair<EventId, uint64_t>;
    std::vector<Key> keys(count);
    std::vector<uint32_t> rank(count), indegree(count);
    std::map<Key, uint32_t> multiplicity;
    for (uint32_t i = 0; i < order.size(); ++i) {
        const auto box = order[i];
        dag.coalesce(box);
        for (const auto arc : dag.outgoing[box]) ++indegree[arc.to];
        rank[box] = i;
        keys[box] = {events[box], shapes[box].signature(events[box])};
        ++multiplicity[keys[box]];
    }
    std::set<Rank> heads;
    std::map<EventId, std::set<Rank>> ready;
    std::map<Key, std::set<Rank>> siblings;
    const auto insert = [&](CensusNode box) {
        auto& queue = ready[events[box]];
        if (!queue.empty()) heads.erase(*queue.begin());
        const Rank item{rank[box], box};
        queue.insert(item);
        heads.insert(*queue.begin());
        if (multiplicity.at(keys[box]) > 1) siblings[keys[box]].insert(item);
    };
    for (const auto box : order)
        if (!indegree[box]) insert(box);
    std::vector<CensusNode> reordered;
    reordered.reserve(order.size());
    while (!heads.empty()) {
        auto next = *heads.begin();
        if (!reordered.empty()) {
            const auto previous = reordered.back();
            if (const auto it = ready.find(events[previous]); it != ready.end()) {
                next = *it->second.begin();
                const auto same = siblings.find(keys[previous]);
                if (same != siblings.end()) next = *same->second.begin();
            }
        }
        const auto box = next.second;
        reordered.push_back(box);
        auto& queue = ready.at(events[box]);
        heads.erase(*queue.begin());
        queue.erase(next);
        if (queue.empty()) ready.erase(events[box]);
        else heads.insert(*queue.begin());
        if (const auto it = siblings.find(keys[box]); it != siblings.end()) {
            it->second.erase(next);
            if (it->second.empty()) siblings.erase(it);
        }
        for (const auto arc : dag.outgoing[box])
            if (--indegree[arc.to] == 0) insert(arc.to);
    }
    if (reordered.size() != order.size()) throw std::logic_error("Dependency cycle after event box packing");
    order = std::move(reordered);
}

void groupWriteGuards(const Graph& graph, std::span<OperationId> writes)
{
    if (writes.size() < 2 || writes.size() >= 4096) return;
    // Shift each state's ranks together so its highest-priority writer is in the last bucket.
    struct Writer {
        OperationId op;
        uint32_t state, enable;
        std::size_t bucket, first = 0;
    };
    std::map<uint32_t, std::size_t> sizes, earliest;
    std::vector<Writer> ordered;
    ordered.reserve(writes.size());
    std::size_t maxWrites = 0;
    for (const auto op : writes) {
        const auto state = stateDeclaration(graph, op).index;
        const auto enable = shape_detail::writeEnable(graph, op);
        auto& size = sizes[state];
        ordered.push_back({op, state, enable.index, size++});
        maxWrites = std::max(maxWrites, size);
    }
    for (auto& writer : ordered) {
        const auto size = sizes.at(writer.state);
        if (size == 1) continue;
        writer.bucket += maxWrites - size;
        if (simplify::logicConstant(graph, shape_detail::writeEnable(graph, writer.op))) continue;
        auto& rank = earliest.try_emplace(writer.enable, writer.bucket).first->second;
        rank = std::min(rank, writer.bucket);
    }
    std::map<std::pair<std::size_t, uint32_t>, std::size_t> appearances;
    for (auto& writer : ordered) {
        if (sizes.at(writer.state) == 1 && earliest.contains(writer.enable)) writer.bucket = earliest.at(writer.enable);
        const auto key = std::pair{writer.bucket, writer.enable};
        writer.first = appearances.try_emplace(key, appearances.size()).first->second;
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const Writer& a, const Writer& b) {
        return std::pair{a.bucket, a.first} < std::pair{b.bucket, b.first};
    });
    std::ranges::transform(ordered, writes.begin(), &Writer::op);
}

void orderEventMembers(const Graph& graph, const EventAnalysis& analysis, Node& box,
                       std::span<const CensusNode> owners, const Dag& dag, CensusNode node,
                       std::span<uint32_t> position, bool contracted);

// Each distinct external notification is one possible wake. Internal data
// edges never add a second notification to a contracted cluster or box.
class StructuralEventCost {
public:
    StructuralEventCost(const Graph& graph, const Schedule& schedule, const EventNodeOwnership& ownership,
                        const Dag& dag, const EventAnalysis& analysis, const LocalValues& phaseValues,
                        bool bundleRegisterWakes, std::size_t threads)
        : schedule_(schedule), clusters_(dag.leaders.size())
    {
        const auto owner = [&](OperationId op) {
            return op ? dag.owner(ownership.ownerByOp[op.index]) : kNoCensusNode;
        };
        struct Writer {
            CensusNode node;
            OperationId port;
            uint32_t wake;
        };
        slang::flat_hash_map<OperationId, Writer, OperationIdHash> writers;
        std::vector<std::vector<OperationId>> members(clusters_.size());
        for (const auto op : schedule.units) {
            const auto kind = graph.opKind(op);
            const auto node = owner(op);
            if (node != kNoCensusNode) members[node].push_back(op);
            if (!isWrite(kind) && !isCall(kind)) continue;
            if (node != kNoCensusNode) {
                clusters_[node].hasEffects = true;
                clusters_[node].hasWrites |= isWrite(kind);
            }
            if (!isWrite(kind))
                continue;
            const auto state = stateDeclaration(graph, op);
            const auto [it, inserted] = writers.try_emplace(state, Writer{node, op, state.index});
            if (!inserted) {
                it->second.port = {};
                if (it->second.node != node) it->second.node = kNoCensusNode;
            }
        }
        // Within one cache group, price co-enabled registers as one potential
        // wake. Their actual change notifications and WAR edges stay separate.
        // Preserve separate sources for placement across cache groups.
        if (bundleRegisterWakes) {
            std::map<std::pair<EventId, uint32_t>, uint32_t> bundles;
            for (const auto op : schedule.units) {
                if (graph.opKind(op) != sim::op::registerWritePort) continue;
                auto& writer = writers.at(stateDeclaration(graph, op));
                if (writer.port != op) continue;
                const auto root = canonicalCopyRoot(graph, shape_detail::writeEnable(graph, op));
                if (simplify::logicConstant(graph, root)) continue;
                const auto key = std::pair{analysis.find(op)->selfEvent, root.index};
                writer.wake = bundles.try_emplace(key, writer.wake).first->second;
            }
        }
        // Each cluster owns disjoint operations. Preserve schedule order
        // within the cluster and finish before the first contraction.
        const auto inspect = [&](CensusNode node, OperationId op) {
            const auto kind = graph.opKind(op);
            auto& cluster = clusters_[node];
            if (kind == simplify::fixedPoint || isCall(kind) || operationEffect(graph, op) == OpEffect::External ||
                ownership.decodeFamilyByNode[node] != kNoCensusNode)
                cluster.guards.eligible = false;
            if (!cluster.hasEffects)
                cluster.size += guide::estimateEmissionSize(kind, guide::emissionSizeWidth(graph, op)).value_or(1);
            for (const auto value : activityOperands(graph, op)) {
                const auto def = graph.valueDef(value);
                if (owner(def) == node || (def && graph.opKind(def) == dialect::grh::op::constant))
                    continue;
                // All values from a single invocation set the same reader
                // bit. Input ports still have separate notification sites.
                if (const auto producer = owner(def); producer != kNoCensusNode)
                    cluster.add(Source::Producer, producer);
                else
                    cluster.add(Source::Value, value.index);
            }
            if (isRead(kind) || isWrite(kind)) {
                cluster.readsState |= isRead(kind);
                const auto state = stateDeclaration(graph, op);
                const auto writer = writers.find(state);
                if (isRead(kind) || writer == writers.end() || writer->second.node != node)
                    cluster.add(Source::State, writer == writers.end() ? state.index : writer->second.wake);
            } else if (isEdgeDrivenCall(graph, op)) {
                cluster.add(Source::Reactivate, op.index);
            } else if (isInputSample(graph, op)) {
                cluster.add(Source::Sample, 0);
            }
        };
        LocalValues decoderValues;
        for (const auto& family : schedule.decodeFamilies) {
            decoderValues.insert(family.input);
            for (const auto& row : family.rows)
                decoderValues.insert(row.result);
        }
        for (const auto value : decoderValues)
            if (const auto node = owner(graph.valueDef(value)); node != kNoCensusNode)
                clusters_[node].guards.eligible = false;
        std::vector<uint32_t> position(ownership.ownerByOp.size());
        simplify::parallelFor(clusters_.size(), threads, [&](CensusNode node) {
            auto& cluster = clusters_[node];
            for (const auto op : members[node]) inspect(node, op);
            if (cluster.hasEffects) {
                Node box;
                box.members = std::move(members[node]);
                if (cluster.hasWrites)
                    orderEventMembers(graph, analysis, box, ownership.ownerByOp, dag, node, position, true);
                else
                    cluster.taskEnable = sharedTaskEnable(graph, box);
                cluster.guards.inspect(graph, box);
                cluster.size = structuralWork(graph, box, phaseValues, decoderValues, cluster.hasWrites);
            }
            std::ranges::sort(cluster.sources);
            cluster.sources.erase(std::ranges::unique(cluster.sources).begin(), cluster.sources.end());
        });
    }

    using WakeKey = std::pair<EventId, std::vector<uint64_t>>;

    void finishArguments(const Dag& dag)
    {
        while (!argumentInputs_.empty())
            materialize(dag, argumentInputs_.begin()->first);
    }

    WakeKey wakeKey(const Dag& dag, CensusNode node, EventId event) const
    {
        auto sources = clusters_[node].sources;
        for (auto& key : sources)
            key = notification(dag, key);
        std::ranges::sort(sources);
        sources.erase(std::ranges::unique(sources).begin(), sources.end());
        return {event, std::move(sources)};
    }

    void trackReaders(const Graph& graph, const EventAnalysis& analysis, const EventNodeOwnership& ownership,
                      const LocalValues& phaseValues)
    {
        // Track actual Compute uses separately from wakes. A fire operand
        // participates in the data DAG, but is not an activity notification.
        inputs_.resize(clusters_.size());
        direct_.reserve(clusters_.size());
        for (const auto& cluster : clusters_)
            direct_.push_back(cluster.sources);
        for (const auto op : schedule_.units) {
            const auto reader = ownership.ownerByOp[op.index];
            if (reader == kNoCensusNode)
                continue;
            const auto operands = graph.opOperands(op);
            for (std::size_t i = 0; i < operands.size(); ++i) {
                const auto def = graph.valueDef(operands[i]);
                if (!def || !analysis.isComputeUse(op, i))
                    continue;
                const auto producer = ownership.ownerByOp[def.index];
                if (producer == kNoCensusNode || producer == reader)
                    continue;
                const auto value = operands[i].index;
                const bool dataOnly = isWrite(graph.opKind(op)) && i == shape_detail::dataOperand(graph, op) &&
                                      !phaseValues.contains(operands[i]);
                inputs_[reader].push_back({value, dataOnly});
                publication(value, producer);
            }
        }
        for (auto& inputs : inputs_) {
            // A non-data use sorts first and vetoes the discount for this reader.
            std::ranges::sort(inputs);
            inputs.erase(std::ranges::unique(inputs, {}, &Input::value).begin(), inputs.end());
            for (const auto input : inputs)
                ++publications_[input.value].readers;
        }
        for (const auto value : phaseValues) {
            const auto def = graph.valueDef(value);
            if (!def) continue;
            const auto producer = ownership.ownerByOp[def.index];
            if (producer != kNoCensusNode)
                ++publication(value.index, producer).readers;
        }
        for (std::size_t value = 0; value < publications_.size(); ++value) {
            const auto producer = publications_[value].producer;
            if (producer == kNoCensusNode) continue;
            ++clusters_[producer].published;
            clusters_[producer].publicationXor ^= static_cast<uint32_t>(value);
        }
    }

    long double widening(CensusNode node, const Event& before, const Event& after) const
    {
        const auto& cluster = clusters_[node];
        if (after.kind == EventKind::Top && before.kind != EventKind::Top) {
            // A state reader eligible without an edge can request a new round.
            const auto continuation = cluster.readsState ? schedule_.fixedCost : 0;
            return cluster.size + static_cast<long double>(continuation) / std::max<std::size_t>(1, schedule_.wakeCost);
        }
        // Each additional detector can enable the whole cluster once.
        if (after.detectors.size() <= before.detectors.size())
            return 0;
        return static_cast<long double>(after.detectors.size() - before.detectors.size()) * clusters_[node].size;
    }

    bool tryMerge(const Dag& dag, CensusNode source, CensusNode target, CensusNode into, long double widenedWork)
    {
        const auto& left = clusters_[source];
        const auto& right = clusters_[target];
        if (target == into && right.taskEnable && !right.published && widenedWork == 0 &&
            !left.hasEffects && left.guards.eligible && left.published == 1 &&
            left.publicationXor != right.taskEnable.index && publications_[left.publicationXor].readers == 1 &&
            right.sources.size() >= 512 && absorbArgument(source, target))
            return true;
        materialize(dag, source);
        materialize(dag, target);
        internal_.clear();
        std::size_t saved = 0;
        bool dataOnly = true;
        for (const auto [value, dataUse] : inputs_[target]) {
            const auto& publication = publications_[value];
            if (publication.owner(dag) == source) {
                dataOnly &= dataUse;
                internal_.push_back(value);
                saved += publication.readers == 1;
            }
        }

        sources_.clear();
        std::ranges::set_union(left.sources, right.sources, std::back_inserter(sources_));
        std::erase_if(sources_, [&](uint64_t key) { return sourceOwner(dag, key) == source; });
        // A fully internal read replaces a boundary load on every target wake.
        const bool privateCone = !left.hasEffects && saved && saved == internal_.size() && saved == left.published;
        const bool localRead = privateCone && left.readsState && inputs_[source].empty();
        const bool guarded = privateCone && !localRead && left.guards.eligible && dataOnly &&
                             right.guards.conditionalWriteOnly();
        const auto leftWork = localRead ? 0 : left.size;
        // The standalone cone ran on every left wake. Inside its new guard
        // only half of the combined wakes execute it. Never credit negative work.
        const auto weight = guarded ? 0.5L : 1.0L;
        const auto taskEnable = !left.hasEffects && left.guards.eligible && right.taskEnable &&
                                !std::ranges::binary_search(internal_, right.taskEnable.index)
                                ? right.taskEnable : ValueId{};
        // Publications unrelated to the incoming cone do not observe it.
        // Keep the relaxed case bounded even for very large write groups.
        const bool guardedData = guarded && left.size + right.size <= 512;
        const bool privateData = privateCone && widenedWork == 0 &&
                                 (guardedData || ((taskEnable || guarded) && !right.published));
        if (!privateData) {
            const auto common = commonWakes(dag, source, target);
            const auto gain = static_cast<long double>(schedule_.boundaryCost) * saved +
                              static_cast<long double>(schedule_.fixedCost) * common;
            const auto extra = leftWork == 0 ? 0.0L :
                std::max(0.0L, weight * distinctWakes(dag, sources_) - leftWakes_.size());
            const auto companion = extra * leftWork + static_cast<long double>(leftWakes_.size() - common) * right.size;
            if (gain <= schedule_.wakeCost * (companion + widenedWork))
                return false;
        }

        // A shared external input loses one reader, as does a value whose
        // target just became internal. Only accepted merges change counts.
        auto publicationXor = left.publicationXor ^ right.publicationXor;
        for (const auto value : internal_)
            if (!--publications_[value].readers) publicationXor ^= value;
        mergedInputs_.clear();
        // An upstream input inherits the guard only through a fully sunk
        // cone. A second use in the target must independently qualify.
        auto first = inputs_[source].begin();
        const auto end = inputs_[source].end();
        for (auto input : inputs_[target]) {
            while (first != end && first->value < input.value) {
                mergedInputs_.push_back({first->value, guarded || first->dataOnly});
                ++first;
            }
            if (first != end && first->value == input.value) {
                --publications_[input.value].readers;
                input.dataOnly &= guarded || first->dataOnly;
                ++first;
            }
            if (!std::ranges::binary_search(internal_, input.value))
                mergedInputs_.push_back(input);
        }
        for (; first != end; ++first)
            mergedInputs_.push_back({first->value, guarded || first->dataOnly});
        mergedInputs_.swap(inputs_[into]);
        clusters_[into].published = left.published + right.published - saved;
        clusters_[into].publicationXor = publicationXor;
        clusters_[into].taskEnable = taskEnable;
        clusters_[into].size = weight * leftWork + right.size;
        clusters_[into].guards = left.guards.join(right.guards);
        clusters_[into].hasWrites = left.hasWrites || right.hasWrites;
        clusters_[into].hasEffects = left.hasEffects || right.hasEffects;
        clusters_[into].readsState = left.readsState || right.readsState;
        sources_.swap(clusters_[into].sources);
        return true;
    }

    long double prepend(CensusNode node, bool reset)
    {
        if (reset) {
            window_.clear();
            size_ = 0;
        }
        const auto& cluster = clusters_[node];
        // Prepending in reverse topological order puts the producer before
        // every possible reader. A value may still need publishing outside
        // this window, but cannot wake a reader within it.
        window_.erase(sourceKey(Source::Producer, node));
        for (auto key : cluster.sources) window_.insert(key);
        size_ += cluster.size;
        // The sum of each individual cluster's own work is constant across cuts.
        return window_.size() * (schedule_.fixedCost + static_cast<long double>(schedule_.wakeCost) * size_);
    }

private:
    static ValueId sharedTaskEnable(const Graph& graph, const Node& box)
    {
        ValueId enable;
        for (const auto operation : box.members) {
            const auto kind = graph.opKind(operation);
            if (kind != sim::op::systemTask) {
                if (isInputSample(graph, operation) || !simplify::removableLocally(graph, operation)) return {};
                continue;
            }
            if (isDelayedDisplay(graph, operation) || !graph.opResults(operation).empty()) return {};
            const auto process = readAttribute<std::string>(graph, operation, "procKind");
            if (process == "initial" || process == "final") return {};
            const auto predicate = graph.opOperands(operation)[1];
            if (enable && enable != predicate) return {};
            enable = predicate;
        }
        return enable;
    }

    enum class Source : uint32_t { Value, State, Reactivate, Sample, Producer };
    // Source indices are dense graph or schedule IDs. A bit per source
    // kind avoids allocating hash nodes on every contraction attempt.
    class WakeSet {
    public:
        bool insert(uint64_t key)
        {
            const auto i = static_cast<uint32_t>(key);
            if (i >= masks_.size())
                masks_.resize(std::max<std::size_t>(std::size_t(i) + 1, 2 * masks_.size()));
            auto& mask = masks_[i];
            if (mask & bit(key)) return false;
            if (!mask) touched_.push_back(i);
            mask |= bit(key);
            ++size_;
            return true;
        }

        bool contains(uint64_t key) const
        {
            const auto i = static_cast<uint32_t>(key);
            return i < masks_.size() && (masks_[i] & bit(key));
        }

        void erase(uint64_t key)
        {
            if (contains(key)) {
                masks_[static_cast<uint32_t>(key)] &= ~bit(key);
                --size_;
            }
        }

        void clear()
        {
            for (auto i : touched_) masks_[i] = 0;
            touched_.clear();
            size_ = 0;
        }

        std::size_t size() const { return size_; }

    private:
        static uint8_t bit(uint64_t key)
        {
            static_assert(static_cast<unsigned>(Source::Producer) < 8);
            return static_cast<uint8_t>(1u << (key >> 32));
        }
        std::vector<uint8_t> masks_;
        std::vector<uint32_t> touched_;
        std::size_t size_ = 0;
    };
    static uint64_t sourceKey(Source kind, uint32_t index) {
        return (static_cast<uint64_t>(kind) << 32) | index;
    }
    struct Input {
        uint32_t value;
        bool dataOnly;
        auto operator<=>(const Input&) const = default;
    };
    struct Guards {
        std::array<uint32_t, 4> roots{};
        unsigned count = 0;
        unsigned runs = 0;
        bool eligible = true;

        bool conditionalWriteOnly() const { return eligible && runs != 0; }

        void add(uint32_t root) {
            if (std::find(roots.begin(), roots.begin() + count, root) != roots.begin() + count) return;
            if (count == roots.size()) eligible = false;
            else roots[count++] = root;
        }

        void inspect(const Graph& graph, const Node& box) {
            std::optional<int64_t> previous;
            ValueId previousEnable;
            for (const auto op : box.members) {
                if (!eligible) break;
                if (!isWrite(graph.opKind(op))) {
                    previous.reset();
                    continue;
                }
                const auto enable = shape_detail::writeEnable(graph, op);
                const auto root = canonicalCopyRoot(graph, enable);
                const auto group = readAttribute<int64_t>(graph, op, simplify::writeGroupAttr);
                if (!group || group != previous || enable != previousEnable) ++runs;
                if (runs > 8 || graph.valueWidth(root) != 1 || simplify::logicConstant(graph, root))
                    eligible = false;
                add(root.index);
                previous = group;
                previousEnable = enable;
            }
        }

        Guards join(const Guards& other) const {
            Guards result = *this;
            result.runs += other.runs;
            result.eligible &= other.eligible && result.runs <= 8;
            for (unsigned i = 0; i < other.count; ++i) result.add(other.roots[i]);
            return result;
        }
    };
    struct Cluster {
        Guards guards;
        ValueId taskEnable;
        double size = 0;
        std::size_t published = 0;
        // When exactly one publication remains, this is its value index.
        uint32_t publicationXor = 0;
        bool readsState = false;
        bool hasEffects = false;
        bool hasWrites = false;
        std::vector<uint64_t> sources;

        void add(Source kind, uint32_t index) {
            sources.push_back(sourceKey(kind, index));
        }
    };
    struct Publication {
        CensusNode producer = kNoCensusNode;
        std::size_t readers = 0;

        CensusNode owner(const Dag& dag) const {
            auto node = producer;
            while (dag.owner(node) != node)
                node = dag.owner(node);
            return node;
        }
    };

    Publication& publication(uint32_t value, CensusNode producer)
    {
        if (value >= publications_.size())
            publications_.resize(std::max<std::size_t>(std::size_t(value) + 1, publications_.size() * 2));
        auto& entry = publications_[value];
        if (entry.producer == kNoCensusNode) entry.producer = producer;
        return entry;
    }

    static CensusNode sourceOwner(const Dag& dag, uint64_t key)
    {
        if (static_cast<Source>(key >> 32) != Source::Producer)
            return kNoCensusNode;
        auto node = static_cast<CensusNode>(key);
        while (dag.owner(node) != node)
            node = dag.owner(node);
        return node;
    }

    // A sole private argument of a terminal task is always accepted. Avoid
    // repeatedly merging the whole sorted input and wake lists for a large
    // call. Only the upstream arguments and the disappearing edge change.
    bool absorbArgument(CensusNode source, CensusNode target)
    {
        const auto& left = clusters_[source];
        auto& right = clusters_[target];
        auto [it, inserted] = argumentInputs_.try_emplace(target);
        auto& inputs = it->second;
        if (inserted) {
            inputs.reserve(inputs_[target].size());
            for (auto input : inputs_[target]) inputs.emplace(input.value, input.dataOnly);
        }
        if (!inputs.erase(left.publicationXor)) return false;
        --publications_[left.publicationXor].readers;
        for (auto input : inputs_[source]) {
            auto [use, added] = inputs.emplace(input.value, input.dataOnly);
            if (!added) {
                --publications_[input.value].readers;
                use->second &= input.dataOnly;
            }
        }
        if (!left.readsState || !inputs_[source].empty()) right.size += left.size;
        right.guards = left.guards.join(right.guards);
        right.readsState |= left.readsState;
        right.sources.insert(right.sources.end(), left.sources.begin(), left.sources.end());
        return true;
    }

    // After contraction the DAG maps each absorbed producer to the task.
    // Restore canonical ordering before any other scoring or sibling lookup.
    void materialize(const Dag& dag, CensusNode node)
    {
        if (argumentInputs_.empty()) return;
        const auto it = argumentInputs_.find(node);
        if (it == argumentInputs_.end()) return;
        auto& inputs = inputs_[node];
        inputs.clear();
        for (auto [value, data] : it->second) inputs.push_back({value, data});
        std::ranges::sort(inputs);
        argumentInputs_.erase(it);
        auto& sources = clusters_[node].sources;
        std::erase_if(sources, [&](uint64_t key) { return sourceOwner(dag, key) == node; });
        std::ranges::sort(sources);
        sources.erase(std::ranges::unique(sources).begin(), sources.end());
    }

    static uint64_t notification(const Dag& dag, uint64_t key)
    {
        const auto producer = sourceOwner(dag, key);
        return producer == kNoCensusNode ? key : sourceKey(Source::Producer, producer);
    }

    std::size_t distinctWakes(const Dag& dag, std::span<const uint64_t> sources)
    {
        projected_.clear();
        for (const auto key : sources)
            projected_.insert(notification(dag, key));
        return projected_.size();
    }

    // Backtrack internal notifications to the semantic nodes that actually
    // produced them. Other writers in the source retain their private guards.
    std::size_t commonWakes(const Dag& dag, CensusNode source, CensusNode target)
    {
        projected_.clear();
        expanded_.clear();
        pending_ = clusters_[target].sources;
        for (std::size_t i = 0; i < pending_.size(); ++i) {
            const auto key = pending_[i];
            if (sourceOwner(dag, key) != source) {
                projected_.insert(notification(dag, key));
                continue;
            }
            const auto producer = static_cast<CensusNode>(key);
            if (expanded_.insert(producer)) {
                const auto& inputs = direct_[producer];
                pending_.insert(pending_.end(), inputs.begin(), inputs.end());
            }
        }
        leftWakes_.clear();
        std::size_t common = 0;
        for (const auto key : clusters_[source].sources) {
            const auto wake = notification(dag, key);
            if (leftWakes_.insert(wake) && projected_.contains(wake)) ++common;
        }
        return common;
    }

    const Schedule& schedule_;
    std::vector<Cluster> clusters_;
    std::vector<std::vector<uint64_t>> direct_;
    std::vector<uint64_t> pending_;
    WakeSet expanded_;
    WakeSet projected_;
    WakeSet leftWakes_;
    std::vector<std::vector<Input>> inputs_;
    std::unordered_map<CensusNode, std::unordered_map<uint32_t, bool>> argumentInputs_;
    std::vector<Publication> publications_;
    std::vector<uint32_t> internal_;
    std::vector<Input> mergedInputs_;
    std::vector<uint64_t> sources_;
    WakeSet window_;
    double size_ = 0;
};

struct SerialEventPlan {
    static constexpr bool finiteSiblings = true;
    static constexpr bool bundleRegisterWakes = true;

    static bool canContract(CensusNode, CensusNode) { return true; }
    static void contracted(CensusNode, CensusNode) {}
    static uint32_t laneOf(CensusNode) { return 0u; }
};

bool sinkSplitEnabled() noexcept
{
    return core::generationFlag("w15-sink-split", true);
}

bool treeR2SplitEnabled() noexcept
{
    return core::generationFlag("w15-tree-r2-split", false);
}

bool postB1SplitEnabled() noexcept
{
    return core::generationFlag("w15-post-b1-split", false);
}

bool megaConeEnabled() noexcept
{
    return treeR2SplitEnabled() || postB1SplitEnabled();
}

constexpr uint64_t kMaxBoxEmissionCost = 6000;
constexpr std::size_t kMegaMaxWays = 6;
constexpr std::size_t kMegaMaxValues = 2560;
constexpr std::size_t kMegaMaxBytes = 8192;

bool hierMegaBoxGuardEnabled(const Schedule& schedule) noexcept
{
    return megaConeEnabled() && schedule.capacity > 1 && schedule.stateCut &&
           schedule.stateCut->hierarchical && core::generationSize("w13-tree-split", 0) >= 2;
}

class ParallelEventPlan {
public:
    ParallelEventPlan(const Graph& graph, const Schedule& schedule, const EventNodeOwnership& ownership,
                      const Dag& dag, std::span<const uint32_t> splitGroups = {})
        : finiteSiblings(schedule.stateCut && !schedule.stateCut->hierarchical),
          bundleRegisterWakes(schedule.cacheGroups == 1),
          splitGroups_(splitGroups),
          hierMegaGuard_(hierMegaBoxGuardEnabled(schedule)),
          maxBoxEmissionCost_(kMaxBoxEmissionCost)
    {
        if (schedule.stateCut) {
            lanes.reserve(ownership.representatives.size());
            for (const auto op : ownership.representatives)
                lanes.push_back(schedule.stateCut->operation[op.index]);
        } else if (schedule.eventContract && schedule.cacheGroups == 2) {
            frontiers_.resize(dag.outgoing.size());
            for (CensusNode node = 0; node < frontiers_.size(); ++node) {
                for (const auto arc : dag.outgoing[node]) {
                    if (arc.kinds != readBeforeWrite) continue;
                    frontiers_[node].releases = true;
                    frontiers_[arc.to].waits = true;
                }
            }
        }
        if (hierMegaGuard_) {
            emissionCost_.assign(ownership.representatives.size(), 4);
            for (const auto op : schedule.units) {
                if (op.index >= ownership.ownerByOp.size()) continue;
                const auto u = ownership.ownerByOp[op.index];
                if (u != kNoCensusNode && u < emissionCost_.size()) {
                    emissionCost_[u] += guide::estimateEmissionSize(
                        graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(1);
                }
            }
        }
    }

    bool canContract(CensusNode from, CensusNode into) const
    {
        if (!splitGroups_.empty() &&
            ((from < splitGroups_.size() && splitGroups_[from] != 0) ||
             (into < splitGroups_.size() && splitGroups_[into] != 0)))
            return false;
        if (!lanes.empty() && lanes[from] != lanes[into])
            return false;
        if (hierMegaGuard_ && from < emissionCost_.size() && into < emissionCost_.size()) {
            const uint64_t cFrom = emissionCost_[from];
            const uint64_t cInto = emissionCost_[into];
            constexpr uint64_t kMinSubstantialPiece = 600;
            constexpr uint64_t kMinLeafOntoFullBox = 160;
            if (cFrom + cInto > maxBoxEmissionCost_ &&
                ((cFrom >= kMinSubstantialPiece && cInto >= kMinSubstantialPiece) ||
                 (std::max(cFrom, cInto) >= maxBoxEmissionCost_ &&
                  std::min(cFrom, cInto) >= kMinLeafOntoFullBox))) {
                return false;
            }
        }
        if (!lanes.empty()) return true;
        if (frontiers_.empty()) return true;
        const auto& left = frontiers_[from];
        const auto& right = frontiers_[into];
        return !(left.releases && right.waits) && !(left.waits && right.releases);
    }

    void contracted(CensusNode from, CensusNode into)
    {
        if (hierMegaGuard_ && from < emissionCost_.size() && into < emissionCost_.size())
            emissionCost_[into] += emissionCost_[from];
        if (frontiers_.empty()) return;
        frontiers_[into].releases |= frontiers_[from].releases;
        frontiers_[into].waits |= frontiers_[from].waits;
    }

    uint32_t laneOf(CensusNode u) const { return (!lanes.empty() && u < lanes.size()) ? lanes[u] : 0u; }

    const bool finiteSiblings;
    const bool bundleRegisterWakes;
    std::vector<uint32_t> lanes;

private:
    struct WarFrontier {
        bool releases = false;
        bool waits = false;
    };
    std::vector<WarFrontier> frontiers_;
    std::span<const uint32_t> splitGroups_;
    bool hierMegaGuard_ = false;
    uint64_t maxBoxEmissionCost_ = kMaxBoxEmissionCost;
    std::vector<uint64_t> emissionCost_;
};

template <typename Plan>
class EventContraction {
public:
    EventContraction(Plan& plan, Dag& dag, NodeEvents& sets, const EffectAggregation& aggregation,
                     std::vector<EventId> external, std::span<const CensusNode> order, bool exactCycles)
        : plan_(plan), dag_(dag), sets_(sets), links_(dag.outgoing.size()), events_(std::move(external)),
          fixed_(links_.size(), emptyEvent), external_(events_), roots_(links_.size(), 1),
          exactCycles_(exactCycles), seen_(links_.size()), proposed_(links_.size(), emptyEvent)
    {
        for (CensusNode from = 0; from < links_.size(); ++from) {
            auto& outgoing = links_[from].outgoing;
            outgoing.reserve(dag.outgoing[from].size());
            for (const auto arc : dag.outgoing[from]) {
                outgoing.emplace(arc.to, arc.kinds);
                links_[arc.to].incoming.emplace(from, arc.kinds);
            }
        }
        for (CensusNode node = 0; node < aggregation.nodes.size(); ++node)
            fixed_[node] = aggregation.nodes[node].event;
        for (const auto node : order | std::views::reverse) {
            if (fixed_[node] != emptyEvent) {
                events_[node] = fixed_[node];
                continue;
            }
            for (const auto& [reader, kinds] : links_[node].outgoing)
                if (kinds & pureData)
                    events_[node] = sets_.join(events_[node], events_[reader]);
        }
    }

    void run(std::span<const CensusNode> order, EventContractionMetrics& metrics, const Graph& graph,
             const Schedule& schedule, const EventAnalysis& analysis, const EventNodeOwnership& ownership,
             std::span<const OperationId> nba, std::size_t threads, const guide::Model* jointModel = nullptr)
    {
        if (exactCycles_ && schedule.exactWakeSources) {
            const auto phaseValues = phasePublications(graph, schedule, nba);
            cost_.emplace(graph, schedule, ownership, dag_, analysis, phaseValues, plan_.bundleRegisterWakes, threads);
            cost_->trackReaders(graph, analysis, ownership, phaseValues);
        }
        metrics.semanticNodes = order.size();
        const auto mergeDegreeOne = [&](std::span<const CensusNode> current) {
            const auto out = metrics.mergeOut1.accepted;
            for (const auto node : current | std::views::reverse) {
                if (dag_.leaders[node] != node) continue;
                const auto successor = singleDataNeighbor(links_[node].outgoing);
                if (successor != kNoCensusNode)
                    consider(node, successor, node, successor, metrics.mergeOut1);
            }
            if (metrics.mergeOut1.accepted != out) rebuildDag();
            const auto in = metrics.mergeIn1.accepted;
            for (const auto node : activeTopologicalOrder()) {
                if (dag_.leaders[node] != node) continue;
                const auto predecessor = singleDataNeighbor(links_[node].incoming);
                if (predecessor != kNoCensusNode)
                    consider(predecessor, node, node, predecessor, metrics.mergeIn1);
            }
            if (metrics.mergeIn1.accepted != in) rebuildDag();
            return metrics.mergeOut1.accepted != out || metrics.mergeIn1.accepted != in;
        };
        mergeDegreeOne(order);
        // Joining sibling readers can leave a producer with just one successor.
        for (unsigned round = 0; cost_ && schedule.capacity > 1 && round < 2; ++round) {
            const auto before = metrics.mergeSiblings.accepted;
            mergeSiblings(schedule.capacityLimit(), metrics.mergeSiblings);
            if (metrics.mergeSiblings.accepted == before) break;
            rebuildDag();
            if (!mergeDegreeOne(activeTopologicalOrder())) break;
        }
        if (cost_ && schedule.sameActivity && schedule.capacity > 1) {
            const auto before = metrics.mergeSiblings.accepted;
            mergeOverlapping(schedule.capacityLimit(), metrics.mergeSiblings);
            if (metrics.mergeSiblings.accepted != before) {
                rebuildDag();
                mergeDegreeOne(activeTopologicalOrder());
            }
        }
        cost_.reset();
        // Phase-8 P8A-3: Bit-Parallel BoolDiff Joint-Activity Horizontal Cover Merging
        // Default OFF (opt-in via -gen-p8-joint-cover=1): Wave 8.2 ablation showed
        // horizontal cross-DAG merges increased task-graph sync edges (+37%) on 8T; kept
        // behind flag for future delta_edges <= 0 guarded research.
        const bool wantJointCover = [] {
            if (const char* v = core::generationOption("p8-joint-cover"); v && v[0] != '\0') {
                const std::string_view sv(v);
                return sv == "1" || sv == "true" || sv == "on";
            }
            return false;
        }();
        if (wantJointCover && schedule.capacity > 1 && jointModel && jointModel->supportsJointActivityCover()) {
            const auto before = metrics.mergeSiblings.accepted;
            mergeJointActivity(schedule.capacityLimit(), metrics.mergeSiblings, graph, schedule, ownership, *jointModel);
            if (metrics.mergeSiblings.accepted != before) {
                rebuildDag();
                mergeDegreeOne(activeTopologicalOrder());
            }
        }
        for (CensusNode node = 0; node < links_.size(); ++node) {
            auto leader = node;
            while (dag_.leaders[leader] != leader)
                leader = dag_.leaders[leader];
            auto current = node;
            while (dag_.leaders[current] != current) {
                const auto next = dag_.leaders[current];
                dag_.leaders[current] = leader;
                current = next;
            }
        }
        metrics.supernodes = order.size() - metrics.mergeOut1.accepted - metrics.mergeIn1.accepted -
                             metrics.mergeSiblings.accepted;
    }

    std::vector<EventId> takeEvents() { return std::move(events_); }
    std::vector<std::size_t> takeRoots() { return std::move(roots_); }

private:
    using Adjacency = std::unordered_map<CensusNode, EdgeMask>;
    using Rejection = std::size_t EventContractionPassMetrics::*;

    static CensusNode singleDataNeighbor(const Adjacency& arcs)
    {
        auto neighbor = kNoCensusNode;
        for (const auto& [next, kinds] : arcs) {
            if (!(kinds & data))
                continue;
            if (neighbor != kNoCensusNode)
                return kNoCensusNode;
            neighbor = next;
        }
        return neighbor;
    }

    // Search for pure siblings with overlapping gates and notifications.
    // Keep effects in their exact domains and charge for all added edges.
    bool sharedGate(CensusNode a, CensusNode b) const
    {
        if (!plan_.finiteSiblings || fixed_[a] != emptyEvent || fixed_[b] != emptyEvent) return false;
        const auto& left = sets_.event(events_[a]);
        const auto& right = sets_.event(events_[b]);
        if (left.kind != EventKind::Gate || right.kind != EventKind::Gate ||
            left.detectors.size() > 3 || right.detectors.size() > 3)
            return false;
        std::size_t common = 0;
        for (const auto detector : left.detectors)
            common += std::ranges::find(right.detectors, detector) != right.detectors.end();
        return common && left.detectors.size() + right.detectors.size() - common <= 3;
    }

    void mergeSiblings(std::size_t limit, EventContractionPassMetrics& metrics)
    {
        cost_->finishArguments(dag_);
        std::map<StructuralEventCost::WakeKey, CensusNode> open;
        // All predecessors have their final representative at insertion.
        // A later cluster cannot reach a previously visited sibling.
        for (const auto node : activeTopologicalOrder()) {
            auto key = cost_->wakeKey(dag_, node, events_[node]);
            if (key.second.empty())
                continue;
            const auto& gate = sets_.event(events_[node]);
            if (plan_.finiteSiblings && fixed_[node] == emptyEvent && gate.kind == EventKind::Gate &&
                gate.detectors.size() > 1 && gate.detectors.size() <= 3)
                key.first = sets_.intern({EventKind::Gate, {gate.detectors.front()}});
            auto [it, inserted] = open.try_emplace(std::move(key), node);
            if (inserted)
                continue;
            const auto into = it->second;
            if (roots_[into] + roots_[node] <= limit &&
                (events_[node] == events_[into] || sharedGate(node, into)))
                consider(into, node, node, into, metrics);
            if (dag_.leaders[node] == node)
                it->second = node;
        }
    }

    // Only a path through a third cluster can make this contraction cyclic.
    void mergeOverlapping(std::size_t limit, EventContractionPassMetrics& metrics)
    {
        // Use the most recent open cluster on each notification as a
        // candidate. Only try the best match once, in topological order.
        cost_->finishArguments(dag_);
        std::unordered_map<uint64_t, CensusNode> last;
        std::vector<unsigned> overlap(links_.size());
        std::vector<CensusNode> candidates;
        for (const auto node : activeTopologicalOrder()) {
            if (roots_[node] >= limit) continue;
            const auto sources = cost_->wakeKey(dag_, node, events_[node]).second;
            if (sources.size() < 2 || sources.size() > 32) continue;
            candidates.clear();
            for (auto key : sources) {
                const auto it = last.find(key);
                if (it == last.end()) continue;
                const auto other = it->second;
                if (roots_[other] + roots_[node] > limit ||
                    (events_[other] != events_[node] && !sharedGate(other, node))) continue;
                if (!overlap[other]++) candidates.push_back(other);
            }
            CensusNode into = node;
            unsigned best = 0;
            for (auto other : candidates) {
                if (overlap[other] > best) {
                    best = overlap[other];
                    into = other;
                }
                overlap[other] = 0;
            }
            if (best * 2 >= sources.size() && best >= 2) {
                const auto previous = cost_->wakeKey(dag_, into, events_[into]).second;
                if (best * 2 >= previous.size() && previous != sources)
                    consider(into, node, node, into, metrics);
            }
            for (auto key : sources) last[key] = dag_.leaders[node];
        }
    }

    // Fail-closed bidirectional reachability check (skipping direct edge src->dst when skipDirect==true).
    // Returns true if a path exists or search budget is exceeded (conservatively rejects merge!).
    bool hasCyclePath(CensusNode src, CensusNode dst, bool skipDirect)
    {
        if (src == dst) return true;
        const auto& out = links_[src].outgoing;
        const auto& in = links_[dst].incoming;
        if (out.empty() || in.empty()) return false;
        if (skipDirect && ((out.size() == 1 || in.size() == 1) && out.contains(dst)))
            return false;
        const auto fMark = ++search_;
        const auto bMark = ++search_;
        queue_.assign(1, src);
        reverseQueue_.assign(1, dst);
        seen_[src] = fMark;
        seen_[dst] = bMark;
        std::size_t fi = 0, bi = 0, visited = 0;
        constexpr std::size_t kMaxSearch = 4096;
        while (fi < queue_.size() && bi < reverseQueue_.size()) {
            const bool rev = links_[reverseQueue_[bi]].incoming.size() < links_[queue_[fi]].outgoing.size();
            const auto node = rev ? reverseQueue_[bi++] : queue_[fi++];
            const auto& edges = rev ? links_[node].incoming : links_[node].outgoing;
            auto& q = rev ? reverseQueue_ : queue_;
            const auto own = rev ? bMark : fMark;
            const auto other = rev ? fMark : bMark;
            for (const auto& arc : edges) {
                if (++visited > kMaxSearch) return true; // Fail-closed!
                const auto next = arc.first;
                if (skipDirect && node == (rev ? dst : src) && next == (rev ? src : dst))
                    continue;
                if (seen_[next] == other) return true;
                if (seen_[next] != own) {
                    seen_[next] = own;
                    q.push_back(next);
                }
            }
        }
        return false;
    }

    // Phase-8 P8A-3: Bit-Parallel BoolDiff Joint-Activity Horizontal Cover Merging.
    void mergeJointActivity(std::size_t limit, EventContractionPassMetrics& metrics, const Graph& graph,
                            const Schedule& schedule, const EventNodeOwnership& ownership,
                            const guide::Model& jointModel)
    {
        guide::JointCoverOptions opts;
        opts.maxCandidates = 8;
        opts.maxMembers = static_cast<std::uint32_t>(std::min<std::size_t>(limit, 64u));
        opts.maxCompanionRatio = 0.05;
        opts.minimumGainTicks = 0.5;
        opts.requireEveryWorkload = true;
        opts.protectColdMembers = true;
        auto ws = jointModel.makeJointActivityWorkspace(opts);
        if (!ws.valid()) return;

        const std::size_t N = links_.size();
        const std::size_t effLimit = std::min<std::size_t>(limit, opts.maxMembers);
        // Gather pure member ops for each surviving leader node (pure deterministic compute only!).
        std::vector<std::vector<OperationId>> members(N);
        std::vector<uint8_t> pureEligible(N, 1u);
        for (CensusNode u = 0; u < N; ++u) {
            if (dag_.leaders[u] != u || fixed_[u] != emptyEvent || roots_[u] >= effLimit)
                pureEligible[u] = 0u;
        }
        for (const auto op : schedule.units) {
            if (op.index >= ownership.ownerByOp.size()) continue;
            const auto orig = ownership.ownerByOp[op.index];
            if (orig == kNoCensusNode) continue;
            auto leader = orig;
            while (dag_.leaders[leader] != leader) leader = dag_.leaders[leader];
            if (!pureEligible[leader]) continue;
            const auto kind = graph.opKind(op);
            if (operationEffect(graph, op) != OpEffect::Pure || isRead(kind) || isWrite(kind) ||
                isCall(kind) || kind == simplify::fixedPoint) {
                pureEligible[leader] = 0u;
                members[leader].clear();
                continue;
            }
            members[leader].push_back(op);
        }

        constexpr guide::JointActivityWorkspace::CoverId kNoCover = UINT32_MAX;
        std::vector<guide::JointActivityWorkspace::CoverId> coverOf(N, kNoCover);
        std::size_t pureClusters = 0;
        for (CensusNode u = 0; u < N; ++u)
            if (pureEligible[u] && !members[u].empty() && members[u].size() <= effLimit) ++pureClusters;
        ws.reserveCovers(pureClusters * 2);
        pureClusters = 0;
        for (CensusNode u = 0; u < N; ++u) {
            if (!pureEligible[u] || members[u].empty()) continue;
            if (members[u].size() > effLimit) {
                pureEligible[u] = 0u;
                continue;
            }
            coverOf[u] = ws.makeCover(members[u]);
            ++pureClusters;
        }
        members.clear();
        members.shrink_to_fit();
        if (pureClusters < 2) return;

        auto tryCommit = [&](CensusNode from, CensusNode into, bool isDirectEdge,
                             const guide::JointMergeContext& ctx) -> bool {
            if (from == into || dag_.leaders[from] != from || dag_.leaders[into] != into) return false;
            if (coverOf[from] == kNoCover || coverOf[into] == kNoCover) return false;
            if (fixed_[from] != emptyEvent || fixed_[into] != emptyEvent) return false;
            if (events_[from] != events_[into]) return false;
            if (roots_[from] + roots_[into] > effLimit) return false;
            if (!plan_.canContract(from, into)) return false;
            if (!ws.respectsUnionCaps(coverOf[from], coverOf[into])) return false;
            const auto score = ws.scoreMerge(coverOf[from], coverOf[into], ctx);
            if (!score.respectsCaps || !score.profitable) return false;
            ++metrics.attempted;
            if (isDirectEdge) {
                if (hasCyclePath(from, into, /*skipDirect=*/true)) {
                    ++metrics.cycles;
                    return false;
                }
            } else {
                if (hasCyclePath(from, into, /*skipDirect=*/false) ||
                    hasCyclePath(into, from, /*skipDirect=*/false)) {
                    ++metrics.cycles;
                    return false;
                }
            }
            external_[into] = sets_.join(external_[into], external_[from]);
            roots_[into] += roots_[from];
            plan_.contracted(from, into);
            dag_.leaders[from] = into;
            mergeLinks(from, into);
            coverOf[into] = ws.merge(coverOf[into], coverOf[from]);
            coverOf[from] = kNoCover;
            ++metrics.accepted;
            ++metrics.sameEvent;
            return true;
        };

        // Pass A: Direct pure DATA edges (u -> v) in reverse topological order.
        std::size_t edgeMerges = 0;
        const auto topoA = activeTopologicalOrder();
        for (auto it = topoA.rbegin(); it != topoA.rend(); ++it) {
            const CensusNode u = *it;
            if (dag_.leaders[u] != u || coverOf[u] == kNoCover) continue;
            CensusNode bestV = kNoCensusNode;
            double bestGain = 0.0;
            bool bestSingleOut = (links_[u].outgoing.size() == 1);
            for (const auto& [v, kinds] : links_[u].outgoing) {
                if (!(kinds & pureData) || (kinds & ~pureData) != 0) continue;
                if (v == u || dag_.leaders[v] != v || coverOf[v] == kNoCover) continue;
                if (events_[u] != events_[v] || roots_[u] + roots_[v] > effLimit || !plan_.canContract(u, v))
                    continue;
                if (!ws.respectsUnionCaps(coverOf[u], coverOf[v])) continue;
                guide::JointMergeContext ctx;
                ctx.dispatchCheckTicks = 2.0;
                ctx.dispatchEnterTicks = 2.5;
                if (bestSingleOut) {
                    ctx.eliminatedNotifyTicks = 4.5;
                    ctx.internalEdgeToggleProb = {0.35, 0.35, 0.35};
                }
                const auto sc = ws.scoreMerge(coverOf[u], coverOf[v], ctx);
                if (sc.respectsCaps && sc.profitable && sc.robustGain > bestGain) {
                    bestGain = sc.robustGain;
                    bestV = v;
                }
            }
            if (bestV != kNoCensusNode) {
                guide::JointMergeContext ctx;
                ctx.dispatchCheckTicks = 2.0;
                ctx.dispatchEnterTicks = 2.5;
                if (bestSingleOut) {
                    ctx.eliminatedNotifyTicks = 4.5;
                    ctx.internalEdgeToggleProb = {0.35, 0.35, 0.35};
                }
                if (tryCommit(u, bestV, /*isDirectEdge=*/true, ctx))
                    ++edgeMerges;
            }
        }
        if (edgeMerges > 0) rebuildDag();

        // Pass B: Structural sibling buckets (D = 8 recent open pure clusters sharing event + island + primary DATA pred).
        std::size_t sibMerges = 0;
        using SibKey = std::tuple<EventId, uint32_t, CensusNode>;
        std::unordered_map<SibKey, std::vector<CensusNode>, slang::hash<SibKey>> buckets;
        const auto topoB = activeTopologicalOrder();
        for (const CensusNode u : topoB) {
            if (dag_.leaders[u] != u || coverOf[u] == kNoCover) continue;
            CensusNode firstPred = kNoCensusNode;
            for (const auto& [p, kinds] : links_[u].incoming) {
                if ((kinds & pureData) && p < firstPred) firstPred = p;
            }
            if (firstPred == kNoCensusNode) continue;
            const uint32_t isl = plan_.laneOf(u);
            auto& bucket = buckets[{events_[u], isl, firstPred}];
            CensusNode bestPeer = kNoCensusNode;
            double bestGain = 0.0;
            guide::JointMergeContext ctx;
            ctx.dispatchCheckTicks = 2.0;
            ctx.dispatchEnterTicks = 2.5;
            for (auto bit = bucket.rbegin(); bit != bucket.rend(); ++bit) {
                const CensusNode peer = *bit;
                if (dag_.leaders[peer] != peer || coverOf[peer] == kNoCover) continue;
                if (links_[peer].outgoing.contains(u) || links_[u].outgoing.contains(peer)) continue;
                if (roots_[peer] + roots_[u] > effLimit || !plan_.canContract(u, peer)) continue;
                if (!ws.respectsUnionCaps(coverOf[u], coverOf[peer])) continue;
                const auto sc = ws.scoreMerge(coverOf[u], coverOf[peer], ctx);
                if (sc.respectsCaps && sc.profitable && sc.robustGain > bestGain) {
                    bestGain = sc.robustGain;
                    bestPeer = peer;
                }
            }
            if (bestPeer != kNoCensusNode && tryCommit(u, bestPeer, /*isDirectEdge=*/false, ctx)) {
                ++sibMerges;
            } else {
                if (bucket.size() >= opts.maxCandidates)
                    bucket.erase(bucket.begin());
                bucket.push_back(u);
            }
        }
        // Pass C: Exact-activity signature bucketing via P8A-3 ws.signatureHash() (zero companion waste!).
        std::size_t sigMerges = 0;
        if (sibMerges > 0) rebuildDag();
        using SigKey = std::tuple<EventId, uint32_t, uint64_t>;
        std::unordered_map<SigKey, std::vector<CensusNode>, slang::hash<SigKey>> sigBuckets;
        const auto topoC = activeTopologicalOrder();
        for (const CensusNode u : topoC) {
            if (dag_.leaders[u] != u || coverOf[u] == kNoCover) continue;
            if (ws.isAlwaysCold(coverOf[u])) continue; // Never co-locate always-cold ops with hot ops
            const uint32_t isl = plan_.laneOf(u);
            const uint64_t sh = ws.signatureHash(coverOf[u]);
            auto& bucket = sigBuckets[{events_[u], isl, sh}];
            CensusNode bestPeer = kNoCensusNode;
            double bestGain = 0.0;
            guide::JointMergeContext ctx;
            ctx.dispatchCheckTicks = 2.0;
            ctx.dispatchEnterTicks = 2.5;
            for (auto bit = bucket.rbegin(); bit != bucket.rend(); ++bit) {
                const CensusNode peer = *bit;
                if (dag_.leaders[peer] != peer || coverOf[peer] == kNoCover) continue;
                if (links_[peer].outgoing.contains(u) || links_[u].outgoing.contains(peer)) continue;
                if (roots_[peer] + roots_[u] > effLimit || !plan_.canContract(u, peer)) continue;
                if (!ws.respectsUnionCaps(coverOf[u], coverOf[peer])) continue;
                const auto sc = ws.scoreMerge(coverOf[u], coverOf[peer], ctx);
                if (sc.respectsCaps && sc.profitable && sc.robustGain > bestGain) {
                    bestGain = sc.robustGain;
                    bestPeer = peer;
                }
            }
            if (bestPeer != kNoCensusNode && tryCommit(u, bestPeer, /*isDirectEdge=*/false, ctx)) {
                ++sigMerges;
            } else {
                if (bucket.size() >= opts.maxCandidates)
                    bucket.erase(bucket.begin());
                bucket.push_back(u);
            }
        }
        if (core::generationFlag("mtask-debug")) {
            std::fprintf(stderr, "[mtask-dbg-p8a3-cover] pureClusters=%zu edgeMerges=%zu sibMerges=%zu sigMerges=%zu\n",
                         pureClusters, edgeMerges, sibMerges, sigMerges);
        }
    }

    // Siblings need not have a direct edge, even with just one neighbor.
    Rejection cycleRejection(CensusNode source, CensusNode target)
    {
        const auto& outgoing = links_[source].outgoing;
        const auto& incoming = links_[target].incoming;
        if (exactCycles_ && (outgoing.empty() || incoming.empty() ||
            ((outgoing.size() == 1 || incoming.size() == 1) && outgoing.contains(target))))
            return nullptr;

        const auto forwardMark = ++search_;
        const auto backwardMark = ++search_;
        queue_.assign(1, source);
        reverseQueue_.assign(1, target);
        seen_[source] = forwardMark;
        seen_[target] = backwardMark;
        std::size_t front = 0, back = 0;
        std::size_t examined = 0;
        // Expand the cheaper end on the current quotient graph. Guided
        // schedules retain their bounded forward traversal.
        while (front < queue_.size() && back < reverseQueue_.size()) {
            const bool reverse = exactCycles_ &&
                links_[reverseQueue_[back]].incoming.size() < links_[queue_[front]].outgoing.size();
            const auto node = reverse ? reverseQueue_[back++] : queue_[front++];
            const auto& edges = reverse ? links_[node].incoming : links_[node].outgoing;
            auto& pending = reverse ? reverseQueue_ : queue_;
            const auto own = reverse ? backwardMark : forwardMark;
            const auto other = reverse ? forwardMark : backwardMark;
            for (const auto& arc : edges) {
                if (!exactCycles_ && examined++ == eventContractionCycleBudget)
                    return &EventContractionPassMetrics::cycleBudget;
                const auto next = arc.first;
                if (node == (reverse ? target : source) && next == (reverse ? source : target))
                    continue;
                if (seen_[next] == other)
                    return &EventContractionPassMetrics::cycles;
                if (seen_[next] != own) {
                    pending.push_back(next);
                    seen_[next] = own;
                }
            }
        }
        return nullptr;
    }

    Rejection upstreamRejection(CensusNode first, CensusNode second, EventId merged)
    {
        const auto propagate = [&](CensusNode reader, EventId demand) -> Rejection {
            for (const auto& [producer, kinds] : links_[reader].incoming) {
                if (!(kinds & pureData) || producer == first || producer == second ||
                    sets_.contains(events_[producer], demand))
                    continue;
                if (fixed_[producer] != emptyEvent)
                    return &EventContractionPassMetrics::rule2Upstream;
                if (demand == topEvent && !cost_)
                    return &EventContractionPassMetrics::topWidening;
                const auto unproposed = proposed_[producer] == emptyEvent;
                const auto previous = unproposed ? events_[producer] : proposed_[producer];
                const auto widened = sets_.join(previous, demand);
                if (previous == widened)
                    continue;
                proposed_[producer] = widened;
                if (unproposed)
                    changes_.push_back(producer);
                work_.push_back(producer);
            }
            return nullptr;
        };
        work_.clear();
        if (const auto rejected = propagate(first, merged))
            return rejected;
        if (const auto rejected = propagate(second, merged))
            return rejected;
        for (std::size_t i = 0; i < work_.size(); ++i) {
            const auto producer = work_[i];
            if (const auto rejected = propagate(producer, proposed_[producer]))
                return rejected;
        }
        return nullptr;
    }

    bool readersFit(CensusNode node, CensusNode other, EventId fixed) const
    {
        if (!sets_.contains(fixed, external_[node]))
            return false;
        return std::ranges::all_of(links_[node].outgoing, [&](const auto& edge) {
            const auto [reader, kinds] = edge;
            return reader == other || !(kinds & pureData) || sets_.contains(fixed, events_[reader]);
        });
    }

    void consider(CensusNode source, CensusNode target, CensusNode from, CensusNode into,
                  EventContractionPassMetrics& metrics)
    {
        if (!plan_.canContract(from, into)) return;
        ++metrics.attempted;
        const auto fixedFrom = fixed_[from], fixedInto = fixed_[into];
        if (fixedFrom != emptyEvent && fixedInto != emptyEvent && fixedFrom != fixedInto) {
            ++metrics.rule1;
            return;
        }
        const auto fixed = fixedFrom == emptyEvent ? fixedInto : fixedFrom;
        const bool same = events_[from] == events_[into];
        const auto merged = fixed == emptyEvent ? sets_.join(events_[from], events_[into]) : fixed;
        if (!same) {
            if (merged == topEvent && !cost_) {
                ++metrics.topWidening;
                return;
            }
            if (fixed != emptyEvent) {
                const auto pure = fixedFrom == emptyEvent ? from : into;
                const auto effect = pure == from ? into : from;
                if (!readersFit(pure, effect, fixed)) {
                    ++metrics.rule2Readers;
                    return;
                }
            }
        }
        if (const auto rejected = cycleRejection(source, target)) {
            ++(metrics.*rejected);
            return;
        }
        auto rejected = same ? nullptr : upstreamRejection(from, into, merged);
        if (!rejected && cost_) {
            long double widenedWork = 0;
            if (!same) {
                const auto widen = [&](CensusNode node, EventId next) {
                    return cost_->widening(node, sets_.event(events_[node]), sets_.event(next));
                };
                widenedWork = widen(from, merged) + widen(into, merged);
                for (const auto changed : changes_)
                    widenedWork += widen(changed, proposed_[changed]);
            }
            if (!cost_->tryMerge(dag_, source, target, into, widenedWork))
                rejected = &EventContractionPassMetrics::cost;
        }
        for (const auto changed : changes_) {
            if (!rejected)
                events_[changed] = proposed_[changed];
            proposed_[changed] = emptyEvent;
        }
        changes_.clear();
        if (rejected) {
            ++(metrics.*rejected);
            return;
        }
        events_[into] = merged;
        fixed_[into] = fixed;
        external_[into] = sets_.join(external_[into], external_[from]);
        roots_[into] += roots_[from];
        plan_.contracted(from, into);
        dag_.leaders[from] = into;
        mergeLinks(from, into);
        ++metrics.accepted;
        if (same)
            ++metrics.sameEvent;
        else if (merged == topEvent)
            ++metrics.acceptedTop;
        else
            ++metrics.finiteWidening;
    }

    void mergeLinks(CensusNode from, CensusNode into)
    {
        dirty_[from] = dirty_[into] = 1;
        auto& retired = links_[from];
        auto& kept = links_[into];
        for (const auto& [reader, kinds] : retired.outgoing) {
            links_[reader].incoming.erase(from);
            if (reader != into) {
                links_[reader].incoming[into] |= kinds;
                kept.outgoing[reader] |= kinds;
            }
        }
        for (const auto& [producer, kinds] : retired.incoming) {
            dirty_[producer] = 1;
            links_[producer].outgoing.erase(from);
            if (producer != into) {
                links_[producer].outgoing[into] |= kinds;
                kept.incoming[producer] |= kinds;
            }
        }
        retired = {};
    }

    void rebuildDag()
    {
        for (CensusNode from = 0; from < links_.size(); ++from) {
            if (!std::exchange(dirty_[from], 0)) continue;
            auto& arcs = dag_.outgoing[from];
            arcs.clear();
            arcs.reserve(links_[from].outgoing.size());
            for (const auto& [to, kinds] : links_[from].outgoing)
                arcs.push_back({to, kinds});
            std::ranges::sort(arcs, {}, &Arc::to);
        }
    }

    std::vector<CensusNode> activeTopologicalOrder() const
    {
        auto order = dag_.topologicalOrder();
        if (order.size() != links_.size())
            throw std::logic_error("B1 data contraction created an event dependency cycle");
        std::erase_if(order, [&](CensusNode node) { return dag_.leaders[node] != node; });
        return order;
    }

    Plan& plan_;
    Dag& dag_;
    NodeEvents& sets_;
    std::vector<ClusterLinks> links_;
    std::vector<uint8_t> dirty_ = std::vector<uint8_t>(links_.size());
    std::vector<EventId> events_;
    std::vector<EventId> fixed_;
    std::vector<EventId> external_;
    std::vector<std::size_t> roots_;
    bool exactCycles_;
    std::optional<StructuralEventCost> cost_;
    std::vector<std::size_t> seen_;
    std::size_t search_ = 0;
    std::vector<CensusNode> queue_;
    std::vector<CensusNode> reverseQueue_;
    std::vector<EventId> proposed_;
    std::vector<CensusNode> changes_;
    std::vector<CensusNode> work_;
};

// Count values which can stop being published when one ready successor
// joins its producer. Repeated uses in the same cluster count once.
using EdgeSavings = std::unordered_map<uint64_t, std::size_t>;

uint64_t edgeKey(CensusNode producer, CensusNode reader)
{
    return (static_cast<uint64_t>(producer) << 32) | reader;
}

EdgeSavings singleReaderValues(const Graph& graph, const Schedule& schedule, const EventAnalysis& analysis,
                              const EventNodeOwnership& ownership, const Dag& dag, std::span<const OperationId> nba)
{
    const auto visible = phasePublications(graph, schedule, nba);
    EdgeSavings savings;
    for (const auto op : schedule.units) {
        const auto source = dag.owner(ownership.ownerByOp[op.index]);
        if (source == kNoCensusNode || dag.outgoing[source].empty())
            continue;
        for (const auto value : graph.opResults(op)) {
            if (visible.contains(value))
                continue;
            auto target = kNoCensusNode;
            for (const auto& use : graph.valueUsers(value)) {
                if (!analysis.isComputeUse(use.operation, use.operandIndex))
                    continue;
                const auto reader = dag.owner(ownership.ownerByOp[use.operation.index]);
                if (reader == source || reader == kNoCensusNode)
                    continue;
                if (target != kNoCensusNode && target != reader) {
                    target = kNoCensusNode;
                    break;
                }
                target = reader;
            }
            if (target != kNoCensusNode)
                ++savings[edgeKey(source, target)];
        }
    }
    return savings;
}

std::vector<CensusNode> orderEventNodes(const Dag& dag, std::span<const EventId> events,
                                        std::span<const uint32_t> originalOrder, const EdgeSavings& savings,
                                        const StructuralEventCost* structural)
{
    // Intern exact (domain, notification set) pairs. Zero never wins a tie.
    std::vector<uint32_t> wakeGroup(dag.leaders.size());
    if (structural) {
        std::map<StructuralEventCost::WakeKey, uint32_t> ids;
        for (CensusNode node = 0; node < dag.leaders.size(); ++node) {
            if (dag.leaders[node] != node)
                continue;
            auto key = structural->wakeKey(dag, node, events[node]);
            if (!key.second.empty())
                wakeGroup[node] = ids.try_emplace(std::move(key), ids.size() + 1).first->second;
        }
    }
    using RankedNode = std::pair<uint32_t, CensusNode>;
    std::map<EventId, std::set<RankedNode>> ready;
    std::unordered_map<uint32_t, std::set<RankedNode>> siblings;
    std::set<RankedNode> heads;
    const auto insert = [&](CensusNode node) {
        auto& group = ready[events[node]];
        const RankedNode rank{originalOrder[node], node};
        if (group.empty()) {
            heads.insert(rank);
        } else if (rank < *group.begin()) {
            heads.erase(*group.begin());
            heads.insert(rank);
        }
        group.insert(rank);
        if (wakeGroup[node])
            siblings[wakeGroup[node]].insert(rank);
    };
    std::vector<uint32_t> indegree(dag.outgoing.size());
    for (const auto& arcs : dag.outgoing)
        for (const auto arc : arcs)
            ++indegree[arc.to];
    for (CensusNode node = 0; node < indegree.size(); ++node)
        if (indegree[node] == 0 && dag.leaders[node] == node)
            insert(node);

    std::vector<CensusNode> ordered;
    ordered.reserve(indegree.size());
    while (!ready.empty()) {
        const auto previous = ordered.empty() ? kNoCensusNode : ordered.back();
        const auto same = previous == kNoCensusNode ? ready.end() : ready.find(events[previous]);
        RankedNode selected = same == ready.end() ? *heads.begin() : *same->second.begin();
        if (previous != kNoCensusNode) {
            RankedNode successor{UINT32_MAX, kNoCensusNode};
            std::size_t bestSavings = 0;
            for (const auto arc : dag.outgoing[previous]) {
                if (!(arc.kinds & data) || indegree[arc.to] || (same != ready.end() && events[arc.to] != same->first))
                    continue;
                const auto it = savings.find(edgeKey(previous, arc.to));
                const auto saved = it == savings.end() ? 0 : it->second;
                const RankedNode candidate{originalOrder[arc.to], arc.to};
                if (saved > bestSavings || (saved == bestSavings && candidate < successor)) {
                    bestSavings = saved;
                    successor = candidate;
                }
            }
            if (!bestSavings && wakeGroup[previous]) {
                const auto it = siblings.find(wakeGroup[previous]);
                if (it != siblings.end())
                    successor = *it->second.begin();
            }
            if (successor.second != kNoCensusNode)
                selected = successor;
        }
        const auto node = selected.second;
        auto group = ready.find(events[node]);
        auto& groupReady = group->second;
        heads.erase(*groupReady.begin());
        groupReady.erase(selected);
        if (wakeGroup[node]) {
            const auto it = siblings.find(wakeGroup[node]);
            it->second.erase(selected);
            if (it->second.empty())
                siblings.erase(it);
        }
        if (groupReady.empty())
            ready.erase(group);
        else
            heads.insert(*groupReady.begin());
        ordered.push_back(node);
        for (const auto arc : dag.outgoing[node])
            if (--indegree[arc.to] == 0)
                insert(arc.to);
    }
    return ordered;
}

// For a fixed right endpoint, count each producer value once if any of
// its readers lies beyond the endpoint (or in a different phase).
// A value stops contributing when the endpoint passes its last reader.
std::vector<CensusNode> packEventClusters(const Graph& graph, const Schedule& schedule,
                                         const EventAnalysis& analysis,
                                         const EventNodeOwnership& ownership, Dag& dag,
                                         std::span<const CensusNode> order,
                                         std::span<EventId> events, NodeEvents& lattice,
                                         std::span<const std::size_t> roots, std::span<const uint32_t> lanes,
                                         const LocalValues& phaseValues, StructuralEventCost* structural,
                                         EventPackingMetrics& metrics, const guide::Model& model,
                                         std::span<const uint32_t> splitGroups = {})
{
    const auto count = order.size();
    std::vector<std::size_t> rank(dag.leaders.size(), count);
    for (std::size_t i = 0; i < count; ++i)
        rank[order[i]] = i;
    std::vector<std::size_t> publications(count);
    std::vector<std::vector<std::pair<std::size_t, std::size_t>>> lastReaders(count);
    const bool guided = model.sampleCount() != 0;
    const bool priceSources = !guided && schedule.exactWakeSources;
    std::vector<EventId> fixed(priceSources ? count : 0, emptyEvent);
    std::vector<std::vector<std::size_t>> upstream(priceSources ? count : 0);
    if (priceSources) {
        for (const auto from : order)
            for (const auto arc : dag.outgoing[from])
                if (arc.kinds & pureData)
                    upstream[rank[arc.to]].push_back(rank[from]);
    }
    const bool hierMegaGuard = hierMegaBoxGuardEnabled(schedule);
    const uint64_t maxBoxEmissionCost = kMaxBoxEmissionCost;
    std::vector<uint64_t> clusterEmissionCost(hierMegaGuard ? count : 0, 4);
    std::vector<Node> clusters(guided ? count : 0);
    for (const auto op : schedule.units) {
        const auto node = ownership.ownerByOp[op.index];
        if (node == kNoCensusNode)
            continue;
        const auto source = rank[dag.owner(node)];
        if (hierMegaGuard)
            clusterEmissionCost[source] += guide::estimateEmissionSize(
                graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(1);
        if (priceSources && analysis.find(op)->selfEvent != emptyEvent)
            fixed[source] = analysis.find(op)->selfEvent;
        if (guided)
            clusters[source].members.push_back(op);
        for (const auto value : graph.opResults(op)) {
            auto last = source;
            for (const auto& use : graph.valueUsers(value)) {
                if (!analysis.isComputeUse(use.operation, use.operandIndex))
                    continue;
                const auto reader = ownership.ownerByOp[use.operation.index];
                if (reader != kNoCensusNode)
                    last = std::max(last, rank[dag.owner(reader)]);
            }
            const auto changes = guided ? guide::count(model.chg(value)) : 1;
            if (phaseValues.contains(value)) {
                publications[source] += changes;
            } else if (last > source) {
                publications[source] += changes;
                lastReaders[last].emplace_back(source, changes);
            }
        }
    }

    std::optional<EventPackingCost> activity;
    if (guided) {
        activity.emplace(model, count);
        LocalValues decoderValues;
        for (const auto& family : schedule.decodeFamilies) {
            decoderValues.insert(family.input);
            for (const auto& row : family.rows)
                decoderValues.insert(row.result);
        }
        std::vector<uint32_t> position(ownership.ownerByOp.size());
        for (std::size_t i = 0; i < count; ++i) {
            auto& node = clusters[i];
            const bool hasWrites = std::ranges::any_of(node.members, [&](OperationId op) {
                return isWrite(graph.opKind(op));
            });
            if (hasWrites)
                orderEventMembers(graph, analysis, node, ownership.ownerByOp, dag, order[i], position, true);
            activity->summarize(graph, i, node, phaseValues, decoderValues, hasWrites);
        }
        clusters.clear();
    } else if (priceSources) {
        metrics.structuralWakeCost = true;
    }

    struct Prefix {
        long double cost = std::numeric_limits<long double>::infinity();
        std::size_t boxes = 0;
        std::size_t begin = 0;
        std::size_t saved = 0; // Publications internalized by the final interval.
        EventId domain = emptyEvent;

        void consider(const Prefix& previous, long double publicationCost, long double execution,
                      std::size_t start, std::size_t internalized, EventId event) {
            const auto total = previous.cost + publicationCost + execution;
            const auto boxCount = previous.boxes + 1;
            if (total < cost || (total == cost && boxCount < boxes))
                *this = {total, boxCount, start, internalized, event};
        }
    };
    std::vector<Prefix> best(count + 1);
    best.front().cost = 0;
    std::vector<Prefix> unrestricted;
    std::vector<std::size_t> clusterPublications;
    if (!guided && schedule.requirePublicationSaving) {
        unrestricted = best;
        clusterPublications = publications;
        metrics.savings.emplace().clusterPublications =
            std::accumulate(publications.begin(), publications.end(), std::size_t{0});
    }
    for (std::size_t end = 1; end <= count; ++end) {
        for (const auto& [source, changes] : lastReaders[end - 1])
            publications[source] -= changes;
        auto event = events[order[end - 1]];
        auto effect = emptyEvent;
        bool mixed = false;
        std::size_t weight = 0, external = 0, saved = 0;
        uint64_t emissionWeight = 0;
        if (activity)
            activity->reset();
        for (std::size_t begin = end; begin != 0;) {
            --begin;
            if (!lanes.empty() && lanes[order[begin]] != lanes[order[end - 1]]) break;
            if (!splitGroups.empty() && begin + 1 != end &&
                ((order[begin] < splitGroups.size() && splitGroups[order[begin]] != 0) ||
                 (order[end - 1] < splitGroups.size() && splitGroups[order[end - 1]] != 0)))
                break;
            const auto clusterWeight = roots.empty() ? std::size_t{1} : roots[order[begin]];
            const bool oversized = clusterWeight > schedule.capacity;
            if (oversized ? begin + 1 != end : clusterWeight > schedule.capacity - weight)
                break;
            if (hierMegaGuard && begin + 1 != end) {
                const uint64_t cCost = clusterEmissionCost[begin];
                constexpr uint64_t kMinSubstantialPiece = 600;
                constexpr uint64_t kMinLeafOntoFullBox = 160;
                if (emissionWeight + cCost > maxBoxEmissionCost &&
                    ((cCost >= kMinSubstantialPiece && emissionWeight >= kMinSubstantialPiece) ||
                     (std::max(cCost, emissionWeight) >= maxBoxEmissionCost &&
                      std::min(cCost, emissionWeight) >= kMinLeafOntoFullBox)))
                    break;
            }
            const auto current = events[order[begin]];
            if (current != event) {
                if (!structural)
                    break;
                event = lattice.join(event, current);
                mixed = true;
            }
            if (structural && fixed[begin] != emptyEvent) {
                if (effect != emptyEvent && effect != fixed[begin])
                    break;
                effect = fixed[begin];
            }
            // Domains only widen, so a fixed effect cannot become eligible
            // again by extending this interval farther to the left.
            if (effect != emptyEvent && event != effect)
                break;
            weight += clusterWeight;
            if (hierMegaGuard) emissionWeight += clusterEmissionCost[begin];
            external += publications[begin];
            long double execution = schedule.fixedCost;
            if (activity)
                execution = activity->prepend(begin, end, schedule);
            else if (structural)
                execution = structural->prepend(order[begin], begin + 1 == end);
            const auto publicationCost = static_cast<long double>(schedule.boundaryCost) * external;
            if (metrics.savings)
                saved += clusterPublications[begin] - publications[begin];
            if (mixed) {
                ++metrics.mixedCandidates;
                bool covered = true;
                for (auto i = begin; i < end && covered; ++i) {
                    const auto node = order[i];
                    if (events[node] == event)
                        continue;
                    for (const auto producer : upstream[i]) {
                        if (producer < begin && !lattice.contains(events[order[producer]], event)) {
                            covered = false;
                            break;
                        }
                    }
                    execution += schedule.wakeCost * structural->widening(node, lattice.event(events[node]), lattice.event(event));
                }
                // A longer interval may internalize the missing producer.
                if (!covered) {
                    ++metrics.mixedUpstream;
                    continue;
                }
            }
            if (metrics.savings) {
                unrestricted[end].consider(unrestricted[begin], publicationCost, execution, begin, saved, event);
                if (end - begin > 1 && saved == 0) {
                    ++metrics.savings->rejectedIntervals;
                    continue; // An earlier producer may save a publication in a longer interval.
                }
            }
            best[end].consider(best[begin], publicationCost, execution, begin, saved, event);
            if (oversized)
                break;
        }
    }

    if (metrics.savings) {
        const auto cuts = [&](const std::vector<Prefix>& table) {
            EventPackingCuts result;
            for (std::size_t end = count; end != 0;) {
                const auto& prefix = table[end];
                ++result.boxes;
                if (end - prefix.begin > 1) {
                    ++result.multiClusterBoxes;
                    if (!prefix.saved)
                        ++result.zeroSavingBoxes;
                }
                result.internalizedValues += prefix.saved;
                end = prefix.begin;
            }
            return result;
        };
        metrics.savings->unrestricted = cuts(unrestricted);
        metrics.savings->selected = cuts(best);
    }

    // Every selected interval is a contiguous part of the cluster DAG's
    // topological order. Map semantic nodes directly to the box leader.
    std::vector<CensusNode> boxes;
    std::vector<CensusNode> boxByCluster(dag.leaders.size(), kNoCensusNode);
    for (std::size_t end = count; end != 0;) {
        const auto begin = best[end].begin;
        const auto leader = order[begin];
        boxes.push_back(leader);
        if (!roots.empty() && roots[leader] > schedule.capacity)
            ++metrics.oversizedClusters;
        bool mixed = false;
        for (auto i = begin; i < end; ++i) {
            mixed |= events[order[i]] != best[end].domain;
            boxByCluster[order[i]] = leader;
        }
        metrics.mixedBoxes += mixed;
        events[leader] = best[end].domain;
        end = begin;
    }
    for (auto& leader : dag.leaders)
        leader = boxByCluster[leader];
    std::ranges::reverse(boxes);
    metrics.boxes = boxes.size();
    return boxes;
}

void orderEventMembers(const Graph& graph, const EventAnalysis& analysis, Node& box,
                       std::span<const CensusNode> owners, const Dag& dag, CensusNode node,
                       std::span<uint32_t> position, bool contracted)
{
    if (box.members.size() < 2)
        return;
    const auto write = [&](OperationId op) { return isWrite(graph.opKind(op)); };
    const auto read = [&](OperationId op) { return isRead(graph.opKind(op)); };
    const auto firstWrite = std::stable_partition(box.members.begin(), box.members.end(),
                                                 [&](OperationId op) { return !write(op); });
    std::stable_sort(firstWrite, box.members.end(),
                     [&](OperationId a, OperationId b) { return writerKey(graph, a) < writerKey(graph, b); });
    groupWriteGuards(graph, {firstWrite, box.members.end()});
    const auto computeCount = static_cast<uint32_t>(firstWrite - box.members.begin());
    const auto member = [&](OperationId op) {
        return op && dag.owner(owners[op.index]) == node;
    };
    // The unit order is already SSA-topological. Move reads first except when
    // a read needs an in-node expression (for example, a dynamic array index).
    const auto needsIndex = [&](OperationId op) {
        return read(op) && std::ranges::any_of(graph.opOperands(op), [&](ValueId operand) {
            const auto producer = graph.valueDef(operand);
            return member(producer) && !read(producer);
        });
    };
    if (std::ranges::none_of(box.members.begin(), firstWrite, needsIndex)) {
        std::stable_partition(box.members.begin(), firstWrite, read);
        return;
    }
    std::vector<std::vector<uint32_t>> users(computeCount);
    std::vector<uint32_t> pending(computeCount);
    for (uint32_t i = 0; i < computeCount; ++i)
        position[box.members[i].index] = i;
    std::set<std::pair<bool, uint32_t>> ready;
    std::optional<uint32_t> previousEffect;
    for (uint32_t i = 0; i < computeCount; ++i) {
        const auto op = box.members[i];
        const auto operands = graph.opOperands(op);
        for (std::size_t j = 0; j < operands.size(); ++j) {
            const auto producer = graph.valueDef(operands[j]);
            if (!member(producer) || !analysis.isComputeUse(op, j))
                continue;
            users[position[producer.index]].push_back(i);
            ++pending[i];
        }
        // A ready array read may move ahead of another read's index cone.
        // Preserve the established order of external calls in that cone.
        if (contracted && operationEffect(graph, op) == OpEffect::External) {
            if (previousEffect) {
                users[*previousEffect].push_back(i);
                ++pending[i];
            }
            previousEffect = i;
        }
        if (pending[i] == 0)
            ready.emplace(!read(op), i);
    }
    std::vector<OperationId> ordered;
    ordered.reserve(computeCount);
    while (!ready.empty()) {
        const auto i = ready.begin()->second;
        ready.erase(ready.begin());
        ordered.push_back(box.members[i]);
        for (const auto user : users[i])
            if (--pending[user] == 0)
                ready.emplace(!read(box.members[user]), user);
    }
    if (ordered.size() != computeCount)
        throw std::logic_error("Event partition members contain an SSA cycle");
    std::ranges::copy(ordered, box.members.begin());
}

void publishEventBoxes(const Graph& graph, Schedule& schedule, const EventAnalysis& analysis,
                       const EffectAggregation& aggregation, const EventNodeOwnership& ownership,
                       const Dag& dag, std::span<const CensusNode> order,
                       std::span<const EventId> events, const auto& eventLattice,
                       std::span<const OperationId> nba, std::span<const std::size_t> clusterRoots = {},
                       std::span<const uint32_t> splitGroups = {})
{
    auto& metrics = schedule.partitionMetrics;
    metrics.effectNodes = aggregation.nodes.size();
    metrics.absorbedOperations = aggregation.absorbedOperations;
    metrics.peeledWriters = nba.size();

    const auto& representatives = ownership.representatives;
    std::vector<uint32_t> position(ownership.ownerByOp.size());
    for (uint32_t i = 0; i < schedule.units.size(); ++i)
        position[schedule.units[i].index] = i;
    schedule.semanticOwners.resize(schedule.units.size(), noSemanticOwner);
    for (const auto op : nba)
        schedule.semanticOwners[position[op.index]] = position[op.index];
    std::vector<NodeId> boxByNode(ownership.representatives.size());
    schedule.nodes.resize(order.size());
    schedule.compute.resize(order.size());
    std::iota(schedule.compute.begin(), schedule.compute.end(), NodeId{0});
    for (NodeId boxId = 0; boxId < order.size(); ++boxId) {
        const auto node = order[boxId];
        boxByNode[node] = boxId;
        auto& box = schedule.nodes[boxId];
        if (!clusterRoots.empty() && clusterRoots[node] > schedule.capacityLimit())
            box.oversizedSemanticRoots = clusterRoots[node];
        if (node < splitGroups.size())
            box.splitGroup = splitGroups[node];
        box.snEvent = eventLattice.event(events[node]);
    }
    for (CensusNode node = 0; node < ownership.decodeFamilyByNode.size(); ++node)
        if (const auto family = ownership.decodeFamilyByNode[node]; family != kNoCensusNode)
            schedule.nodes[boxByNode[dag.owner(node)]].decodeFamilies.push_back(family);
    for (uint32_t i = 0; i < schedule.units.size(); ++i) {
        const auto op = schedule.units[i];
        const auto node = ownership.ownerByOp[op.index];
        if (node == kNoCensusNode)
            continue;
        schedule.semanticOwners[i] = position[representatives[node].index];
        schedule.nodes[boxByNode[dag.owner(node)]].members.push_back(op);
    }

    std::unordered_map<OperationId, std::size_t, OperationIdHash> stateIndex;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind != dialect::grh::op::registerDecl && kind != dialect::grh::op::latch)
            continue;
        stateIndex.emplace(op, schedule.states.size());
        schedule.states.push_back(State{.declaration = op});
    }
    for (const auto op : nba)
        schedule.states[stateIndex.at(stateDeclaration(graph, op))].nba.push_back(op);
    for (auto& state : schedule.states)
        std::ranges::sort(state.nba, {}, [&](OperationId op) { return writerKey(graph, op); });
    for (NodeId boxId = 0; boxId < order.size(); ++boxId) {
        auto& box = schedule.nodes[boxId];
        orderEventMembers(graph, analysis, box, ownership.ownerByOp, dag, order[boxId], position,
                          !clusterRoots.empty() || schedule.capacity > 1);
        setEventNodeLegacyFields(graph, box);
        for (const auto op : box.members) {
            const auto kind = graph.opKind(op);
            if (!isRead(kind) && !isWrite(kind))
                continue;
            auto& state = schedule.states[stateIndex.at(stateDeclaration(graph, op))];
            auto& entries = isRead(kind) ? state.readers : state.writers;
            if (entries.empty() || entries.back() != boxId)
                entries.push_back(boxId);
        }
    }
}

NodeKind legacyMemberKind(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    if (isWrite(kind))
        return NodeKind::Write;
    if (isCall(kind))
        return NodeKind::Call;
    return NodeKind::Combinational;
}

} // namespace

void setEventNodeLegacyFields(const Graph& graph, Node& node)
{
    // The current statistics still group nodes by the old effect categories.
    node.kind = NodeKind::Combinational;
    node.gate.clear();
    for (const auto op : node.members) {
        const auto kind = legacyMemberKind(graph, op);
        if (kind == NodeKind::Combinational)
            continue;
        node.kind = kind;
        node.gate = node.snEvent->detectors;
        break;
    }
}

void requireLegacyEventProjection(const Graph& graph, const Schedule& schedule)
{
    if (schedule.partitionMode != PartitionMode::EventTwoLayer)
        return;
    for (NodeId id = 0; id < schedule.nodes.size(); ++id) {
        const auto& node = schedule.nodes[id];
        if (std::ranges::any_of(node.members, [&](OperationId op) {
                return legacyMemberKind(graph, op) != node.kind;
            })) {
            throw std::invalid_argument("Cannot project mixed supernode " + std::to_string(id) +
                                        " to a legacy node kind");
        }
    }
}

static EventGuideMetrics summarizeGuide(const Schedule& schedule, const guide::Model& folded, const guide::Model& model)
{
    EventGuideMetrics metrics{.samples = model.sampleCount(), .operations = schedule.units.size()};
    for (const auto op : schedule.units) {
        metrics.rawNeedHits += guide::count(model.need(op));
        metrics.foldedNeedHits += guide::count(folded.need(op));
    }
    std::vector<uint64_t> wake(metrics.samples / 64 + (metrics.samples % 64 != 0));
    for (const auto& node : schedule.nodes) {
        std::ranges::fill(wake, 0);
        for (const auto op : node.members) {
            const auto need = folded.need(op);
            for (std::size_t i = 0; i < wake.size(); ++i)
                wake[i] |= need.words[i];
        }
        metrics.boxExecutedOps += guide::count({wake, metrics.samples}) * node.members.size();
    }
    for (const auto& boundary : schedule.boundaries) {
        if (boundary.producer != noNode && !boundary.consumers.empty())
            metrics.crossBoxNotifications += guide::count(model.chg(boundary.value)) * boundary.consumers.size();
    }
    return metrics;
}

EventGuideMetrics collectEventGuideMetrics(const Graph& graph, const Schedule& schedule,
                                          const EventAnalysis& analysis, const guide::Model& model)
{
    auto folded = model;
    if (schedule.capacity == 1 || schedule.units.empty()) {
        guide::foldEventNeeds(folded, graph, analysis, schedule.units);
    } else {
        NodeEvents lattice(analysis);
        const auto maxIndex = std::ranges::max(schedule.units, {}, &OperationId::index).index;
        constexpr auto noDomain = std::numeric_limits<EventId>::max();
        std::vector<EventId> bySlot(static_cast<std::size_t>(maxIndex) + 1, noDomain);
        for (const auto& node : schedule.nodes) {
            const auto domain = lattice.intern(node.snEvent.value());
            for (const auto op : node.members)
                bySlot[op.index] = domain;
        }
        std::vector<EventId> domains;
        domains.reserve(schedule.units.size());
        for (const auto op : schedule.units) {
            const auto* annotation = analysis.find(op);
            const auto own = annotation->selfEvent ? annotation->selfEvent : annotation->userEvent;
            domains.push_back(bySlot[op.index] == noDomain ? own : bySlot[op.index]);
        }
        guide::foldEventNeeds(folded, graph, analysis, schedule.units, {lattice.domains(), domains});
    }
    return summarizeGuide(schedule, folded, model);
}

// P3A-1: Pre-B3 low-fanout WAR seed selection (strictly multi-CCD `cacheGroups > 1` only).
// Runs immediately after the first acyclic mandatory DAG, before EventContraction / packEventClusters,
// never mutating `schedule.demand->writers` and preserving the mandatory DAG as automatic rollback.
std::vector<OperationId> selectPreB3WarSeeds(const Graph& graph, const Schedule& schedule,
                                             const EffectAggregation& aggregation,
                                             const EventNodeOwnership& ownership, const Dag& dag,
                                             std::span<const CensusNode> order,
                                             std::span<const OperationId> existingNba,
                                             const guide::Model& model)
{
    if (schedule.cacheGroups <= 1 || schedule.simThreads < 16 || schedule.stateCut ||
        model.sampleCount() == 0 || order.size() < 1024)
        return {};
    if (const auto* m = core::generationOption("selective-nba-mode"); m && (std::string_view(m) == "off" || std::string_view(m) == "0"))
        return {};
    std::size_t preBudget = 32;
    if (const auto* v = core::generationOption("war-pre-budget"); v && v[0] != '\0') {
        char* end = nullptr;
        const auto n = std::strtoull(v, &end, 10);
        if (end && end != v && n <= 1024) preBudget = static_cast<std::size_t>(n);
    }
    if (preBudget == 0)
        return {};
    std::size_t preFanout = 16;
    if (const auto* v = core::generationOption("war-pre-fanout"); v && v[0] != '\0') {
        char* end = nullptr;
        const auto n = std::strtoull(v, &end, 10);
        if (end && end != v && n >= 1 && n <= 4096) preFanout = static_cast<std::size_t>(n);
    }

    const std::size_t N = dag.outgoing.size();
    std::unordered_set<OperationId, OperationIdHash> alreadyNba(existingNba.begin(), existingNba.end());

    // 1. Collect all active Compute write ops per registerDecl & find dominant clock fire value.
    std::unordered_map<OperationId, std::vector<std::pair<OperationId, CensusNode>>, OperationIdHash> writesByState;
    std::unordered_map<uint32_t, std::size_t> fireCounts;
    std::size_t totalRegWrites = 0;
    for (CensusNode eff = 0; eff < aggregation.nodes.size(); ++eff) {
        for (const auto op : aggregation.nodes[eff].effects) {
            const auto kind = graph.opKind(op);
            if (!isWrite(kind)) continue;
            const auto decl = stateDeclaration(graph, op);
            if (!decl || graph.opKind(decl) != dialect::grh::op::registerDecl) continue;
            writesByState[decl].emplace_back(op, eff);
            if (kind != sim::op::latchWritePort) {
                const auto args = graph.opOperands(op);
                if (!args.empty()) {
                    ++fireCounts[args[0].index];
                    ++totalRegWrites;
                }
            }
        }
    }
    uint32_t domFire = UINT32_MAX;
    std::size_t domCnt = 0;
    for (const auto& [valIdx, cnt] : fireCounts) {
        if (cnt > domCnt || (cnt == domCnt && valIdx < domFire)) {
            domCnt = cnt;
            domFire = valIdx;
        }
    }
    const bool enforceDomFire = totalRegWrites >= 64 && domCnt * 2 >= totalRegWrites;

    // 2. Filter to single-writer native <=64b 2-state scalar posedge registerDecls (P3C sparse-compatible).
    struct SeedState {
        OperationId decl;
        OperationId writeOp;
        CensusNode writerNode = kNoCensusNode;
        uint32_t bytes = 1;
        std::vector<CensusNode> readers;
    };
    std::vector<SeedState> cands;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> declToCand;
    for (const auto& [decl, wList] : writesByState) {
        if (wList.size() != 1) continue;
        const auto [wOp, wNode] = wList.front();
        if (alreadyNba.contains(wOp)) continue;
        const auto kind = graph.opKind(wOp);
        if (kind == sim::op::latchWritePort || !readAttribute<int64_t>(graph, wOp, "writerOrder").has_value())
            continue;
        const auto args = graph.opOperands(wOp);
        if (enforceDomFire && (args.empty() || args[0].index != domFire))
            continue;
        const auto stType = dialect::grh::stateLogicalType(graph, decl);
        if (stType.kind != ValueType::Logic || stType.domain != LogicDomain::TwoState ||
            !stType.shape.empty() || stType.width < 1 || stType.width > 64)
            continue;
        declToCand.emplace(decl, cands.size());
        cands.push_back({decl, wOp, wNode, static_cast<uint32_t>((stType.width + 7) / 8), {}});
    }
    if (cands.empty())
        return {};

    // Collect reader DAG nodes for each candidate state.
    for (const auto op : graph.operations()) {
        if (!isRead(graph.opKind(op))) continue;
        const auto it = declToCand.find(stateDeclaration(graph, op));
        if (it == declToCand.end()) continue;
        const auto rNode = op.index < ownership.ownerByOp.size() ? dag.owner(ownership.ownerByOp[op.index]) : kNoCensusNode;
        if (rNode != kNoCensusNode && rNode != cands[it->second].writerNode)
            cands[it->second].readers.push_back(rNode);
    }
    for (auto& c : cands) {
        std::ranges::sort(c.readers);
        c.readers.erase(std::unique(c.readers.begin(), c.readers.end()), c.readers.end());
    }

    // 3. Compute calibrated node weights & forward/backward CP distances on the mandatory DAG.
    std::vector<std::vector<OperationId>> nodeMembers(N);
    std::vector<uint64_t> nodeStaticCost(N, 4);
    for (const auto op : schedule.units) {
        if (op.index >= ownership.ownerByOp.size()) continue;
        const auto u = dag.owner(ownership.ownerByOp[op.index]);
        if (u == kNoCensusNode || u >= N) continue;
        nodeMembers[u].push_back(op);
        nodeStaticCost[u] += guide::estimateEmissionSize(graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(1);
    }
    std::vector<uint64_t> nodeW(N, 1);
    for (CensusNode u = 0; u < N; ++u) {
        const uint64_t sc = nodeStaticCost[u];
        const uint64_t maxSane = std::max<uint64_t>(sc * 8, 65536);
        nodeW[u] = std::clamp<uint64_t>(model.calibratedNodeWeight(sc, nodeMembers[u]), 1, maxSane);
    }
    std::vector<uint64_t> topD(N, 0), botD(N, 0);
    uint64_t cp0 = 1;
    for (auto u : order) {
        topD[u] += nodeW[u];
        if (topD[u] > cp0) cp0 = topD[u];
        for (const auto& arc : dag.outgoing[u])
            if (topD[u] > topD[arc.to]) topD[arc.to] = topD[u];
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const auto u = *it;
        uint64_t maxS = 0;
        for (const auto& arc : dag.outgoing[u])
            if (botD[arc.to] > maxS) maxS = botD[arc.to];
        botD[u] = nodeW[u] + maxS;
    }

    // Index WAR-only arcs (readBeforeWrite set and NO data/writerOrder/effectOrder).
    const auto arcKey = [](CensusNode u, CensusNode v) -> uint64_t {
        return (static_cast<uint64_t>(u) << 32) | static_cast<uint64_t>(v);
    };
    std::unordered_set<uint64_t> warOnlyArcs;
    warOnlyArcs.reserve(N * 2);
    for (CensusNode u = 0; u < N; ++u) {
        for (const auto& arc : dag.outgoing[u]) {
            if ((arc.kinds & readBeforeWrite) != 0 &&
                (arc.kinds & (data | writerOrder | effectOrder)) == 0)
                warOnlyArcs.insert(arcKey(u, arc.to));
        }
    }
    if (warOnlyArcs.empty())
        return {};

    // 4. Score eligible low-fanout WAR states by slack-weighted CP exposure / sparse commit cost.
    struct ScoredSeed {
        double score;
        OperationId writeOp;
    };
    std::vector<ScoredSeed> scored;
    const double slackScale = std::max(1.0, 0.05 * static_cast<double>(cp0));
    for (const auto& c : cands) {
        if (c.readers.empty() || c.readers.size() > preFanout) continue;
        double gain = 0.0;
        for (auto r : c.readers) {
            if (!warOnlyArcs.contains(arcKey(r, c.writerNode))) continue;
            const uint64_t tu = topD[r];
            const uint64_t bv = botD[c.writerNode];
            const uint64_t gainBound = std::min(tu, bv);
            if (gainBound * 20 < cp0) continue;
            const uint64_t pathLen = tu + bv;
            const double slack = pathLen < cp0 ? static_cast<double>(cp0 - pathLen) : 0.0;
            gain += std::exp(-slack / slackScale) * static_cast<double>(gainBound);
        }
        if (gain <= 0.0) continue;
        const double pChg = std::clamp(model.stateChangeProb(c.decl), 0.005, 1.0);
        const double cost = 1.0 + static_cast<double>(c.bytes) * 0.25 +
                            1.5 * pChg * static_cast<double>(c.readers.size());
        scored.push_back({gain / cost, c.writeOp});
    }
    if (scored.empty())
        return {};
    std::ranges::sort(scored, [](const ScoredSeed& a, const ScoredSeed& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.writeOp.index < b.writeOp.index;
    });
    const auto take = std::min(preBudget, scored.size());
    std::vector<OperationId> out;
    out.reserve(take);
    for (std::size_t i = 0; i < take; ++i)
        out.push_back(scored[i].writeOp);
    if (core::generationFlag("mtask-debug")) {
        std::fprintf(stderr, "[mtask-dbg-preb3] seeded=%zu/%zu (cands=%zu, cp0=%llu)\n",
                     out.size(), preBudget, scored.size(), static_cast<unsigned long long>(cp0));
    }
    return out;
}

double StaticSplitPolicy::margin(bool hot, bool mega, bool wide) const noexcept {
    if (wide) return mega ? std::max(48., 220 * rho) : std::max(64., 400 * rho);
    return hot || mega ? std::max(32., 180 * rho) : std::max(48., 250 * rho);
}

double StaticSplitPolicy::overhead(bool mega, unsigned ways, unsigned values, unsigned bytes) noexcept {
    return mega ? 110.0 + 16.0 * ways + 0.08 * values + 0.08 * bytes
                : 120.0 + 12.0 * ways + 4.0 * values + 0.25 * bytes;
}

double StaticSplitPolicy::gain(double start, double ticks, double release, double last,
                               double overhead, double residual) noexcept {
    return start + ticks - (std::max(release, last + overhead) + residual);
}

namespace {

void groupParallelRegions(const Dag& dag, std::vector<CensusNode>& sequence)
{
    std::vector<CensusNode> region(dag.outgoing.size(), kNoCensusNode);
    for (auto index = sequence.size(); index-- > 0;) {
        const auto node = sequence[index];
        const auto& edges = dag.outgoing[node];
        region[node] = static_cast<CensusNode>(index);
        if (edges.empty()) continue;
        const auto target = region[edges.front().to];
        if (std::ranges::all_of(edges, [&](const auto& edge) { return region[edge.to] == target; }))
            region[node] = target;
    }
    std::ranges::stable_sort(sequence, {}, [&](auto node) { return region[node]; });
}

struct EventClusters {
    std::vector<EventId> events;
    NodeEvents lattice;
    std::vector<std::size_t> roots;
};

struct EventPricing {
    guide::Model folded;
    std::chrono::steady_clock::time_point start;
    LocalValues phaseValues;
    std::optional<StructuralEventCost> structural;
    EdgeSavings savings;

    StructuralEventCost* cost() { return structural ? &*structural : nullptr; }
};

// Zero-allocation span check matching StructuralEventCost::sharedTaskEnable:
// returns the single shared non-returning systemTask predicate when the entire
// operation span is purely local argument compute for that predicate (so shape.cpp
// wraps the whole emitted node behind `if (enable)`).
ValueId sharedTaskEnableSpan(const Graph& graph, std::span<const OperationId> ops)
{
    ValueId enable;
    for (const auto operation : ops) {
        const auto kind = graph.opKind(operation);
        if (kind != sim::op::systemTask) {
            if (isInputSample(graph, operation) || !simplify::removableLocally(graph, operation)) return {};
            continue;
        }
        if (isDelayedDisplay(graph, operation) || !graph.opResults(operation).empty()) return {};
        const auto process = readAttribute<std::string>(graph, operation, "procKind");
        if (process == "initial" || process == "final") return {};
        const auto operands = graph.opOperands(operation);
        if (operands.size() < 2) return {};
        const auto predicate = operands[1];
        if (enable && enable != predicate) return {};
        enable = predicate;
    }
    return enable;
}

std::pair<double, uint64_t> estimateClusterLiveTicks(const Graph& graph, std::span<const OperationId> ops,
                                                     const guide::Model* costModel, bool megaCone,
                                                     const StaticPredefModel* staticModel)
{
    uint64_t cost = 4;
    for (auto op : ops)
        cost += guide::estimateEmissionSize(graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(1);
    const bool guided = costModel && costModel->sampleCount() > 0;
    double ticks = static_cast<double>(ops.size());
    if (staticModel) {
        ticks = staticModel->clusterLiveTicks(ops);
    } else if (guided) {
        ticks = static_cast<double>(std::clamp<uint64_t>(
            costModel->calibratedNodeWeight(cost, ops, megaCone ? 0.0 : -1.0),
            1, std::max<uint64_t>(cost * 8, 65536)));
    }
    if (megaCone && ops.size() >= 64) {
        // Prevent dormant single-predicate systemTask monoliths behind `if (taskEnable)`
        // from inflating islandCP and masking hot critical-path candidates.
        if (const auto enable = sharedTaskEnableSpan(graph, ops)) {
            if (staticModel) {
                double body = 4, enProb = 0.01;
                bool found = false;
                for (auto op : ops) {
                    body += staticModel->bodyTicks(op);
                    if (staticModel->activityEnabled && !found && graph.opKind(op) == sim::op::systemTask) {
                        enProb = staticModel->enableProb(op);
                        found = true;
                    }
                }
                if (enProb < 0.10) ticks = std::min(ticks, 28.0 + body * enProb);
            } else {
                const double enProb = guided ? std::clamp(costModel->trueProb(enable), 0.0, 1.0) : 0.01;
                if (enProb < 0.10)
                    ticks = 28.0 + ticks * enProb;
            }
        }
    }
    return {ticks, cost};
}

bool isStructuralSpineOp(OperationKind kind) noexcept
{
    return kind == dialect::grh::op::concat ||
           kind == dialect::grh::op::arrayCreate ||
           kind == dialect::grh::op::combArrayUpdate ||
           kind == dialect::grh::op::replicate ||
           kind == dialect::grh::op::sliceStatic ||
           kind == dialect::grh::op::sliceArray ||
           kind == dialect::grh::op::assign ||
           kind == sim::op::bitpack;
}

// A cut is a set of disjoint backward-closed branches and one residual join.
// The join keeps the original representative, including all visible outputs.
struct FanInCut {
    double gain = 0;
    std::size_t ways = 0;
    std::vector<uint8_t> branch; // 0 = join, 1..ways = independent producers
};

struct SplitDiagnostics {
    double body = 0, live = 0, earned = 0, anchored = 0, largest = 0;
    double gross = 0, overhead = 0, net = 0;
    unsigned residual = 0, single = 0, wide = 0, dependent = 0, negative = 0, wideMargin = 0, margin = 0;
    void log(uint32_t island, uint32_t node, double rho) const {
        std::fprintf(stderr, "[w13-candidate] island=%u node=%u rho=%.4f body=%.1f live=%.1f rawWake=%.4f "
            "earned=%.1f largest=%.1f gross=%.1f overhead=%.1f net=%.1f anchoredFraction=%.4f "
            "residualTooLarge=%u singleConnectedComponent=%u publicationTooWide=%u noIndependentBranches=%u "
            "negativeNetGain=%u belowWideMargin=%u belowFinalMargin=%u\n", island, node, rho, body, live,
            body ? earned / body : 0, earned, largest, gross, overhead, net, anchored, residual, single,
            wide, dependent, negative, wideMargin, margin);
    }
};

template <typename ResolveOwner>
FanInCut findFanInCut(const Graph& graph, const EventAnalysis& analysis,
                      std::span<const OperationId> ops, OperationId root,
                      CensusNode owner, ResolveOwner&& resolveOwner,
                      std::span<const double> finish, double start, double ticks,
                      std::size_t maxWays, std::size_t maxValues, std::size_t maxBytes,
                      const StaticPredefModel* staticModel, SplitDiagnostics& diag, bool hot, bool megaMode = false,
                      const std::unordered_set<uint32_t>* anchoredOps = nullptr,
                      const LocalValues* phaseVisible = nullptr)
{
    const StaticSplitPolicy policy(staticModel);
    const auto n = ops.size();
    std::vector<double> earned(policy.enabled ? n : 0);
    if (policy.enabled) {
        const bool guarded = bool(sharedTaskEnableSpan(graph, ops));
        double guard = 1;
        for (uint32_t i = 0; i < n; ++i) {
            const auto op = ops[i];
            const double body = staticModel->bodyTicks(op);
            diag.body += body;
            diag.live += staticModel->liveTicks(op);
            earned[i] = body * std::max(0., (staticModel->wakeProb(op) - 0.02) / 0.98);
            diag.earned += earned[i];
            if (guarded && graph.opKind(op) == sim::op::systemTask)
                guard = staticModel->enableProb(op);
        }
        // Cap the unhedged estimate once, without multiplying already attenuated payloads again.
        if (diag.earned > guard * diag.body) {
            for (auto& x : earned) x *= guard * diag.body / diag.earned;
            diag.earned = guard * diag.body;
        }
    }
    if (n < 16 || maxWays < 2) return {};
    maxWays = std::min<std::size_t>(maxWays, 8);
    std::unordered_map<uint32_t, uint32_t> local;
    local.reserve(n);
    std::unordered_set<OperationId, OperationIdHash> written;
    std::vector<std::vector<uint32_t>> pred(n), succ(n);
    std::vector<double> work(n), ready(n), subtree(n);
    std::vector<uint8_t> join(n);
    double total = 0;
    // schedule.units is SSA ordered, but an aggregate's representative is
    // its FIRST effect, not necessarily the last member or its only sink.
    for (uint32_t i = 0; i < n; ++i) {
        const auto op = ops[i];
        const auto kind = graph.opKind(op);
        const auto effect = operationEffect(graph, op);
        bool externalPhaseUse = false;
        if (phaseVisible) {
            for (const auto res : graph.opResults(op)) {
                if (phaseVisible->contains(res) || graph.valueIsOutput(res) || graph.valueIsInout(res)) {
                    externalPhaseUse = true;
                    break;
                }
                for (const auto& use : graph.valueUsers(res)) {
                    if (analysis.outsideUserReasons(use.operation, use.operandIndex)) {
                        externalPhaseUse = true;
                        break;
                    }
                }
                if (externalPhaseUse) break;
            }
        }
        const bool anchoredDecode = anchoredOps && anchoredOps->contains(op.index);
        join[i] = op == root || anchoredDecode || externalPhaseUse || kind == simplify::fixedPoint ||
                  (effect != OpEffect::Pure && effect != OpEffect::ReadState) ||
                  analysis.find(op)->selfEvent != emptyEvent;
        if (isWrite(kind)) written.insert(stateDeclaration(graph, op));
        // No RAW edge kind exists in the census. Keep a possible RAW pair
        // local. Extracting an earlier read exposes only a forward WAR.
        if (effect == OpEffect::ReadState &&
            (!isRead(kind) || written.contains(stateDeclaration(graph, op)))) join[i] = 1;
        const auto inputs = graph.opOperands(op);
        for (std::size_t j = 0; j < inputs.size(); ++j) {
            const auto def = graph.valueDef(inputs[j]);
            if (!def) continue;
            const auto source = resolveOwner(def);
            if (source == owner) {
                const auto it = local.find(def.index);
                if (it == local.end() || !analysis.isComputeUse(op, j)) return {};
                const auto p = it->second;
                join[i] |= join[p]; // forward closure of every anchored operation
                pred[i].push_back(p);
                succ[p].push_back(i);
            } else if (source < finish.size() && analysis.isComputeUse(op, j)) {
                ready[i] = std::max(ready[i], finish[source]);
            }
        }
        local.emplace(op.index, i);
        work[i] = staticModel ? staticModel->liveTicks(op)
                              : guide::estimateEmissionSize(kind, guide::emissionSizeWidth(graph, op)).value_or(1);
        total += work[i];
    }
    if (total <= 0 || !local.contains(root.index)) return {};
    if (megaMode) {
        // Multi-output clusters can have multiple terminal sinks with no intra-cluster
        // successors; keep all terminal sinks in the join.
        for (uint32_t i = 0; i < n; ++i)
            if (succ[i].empty()) join[i] = 1;
    }
    std::vector<std::size_t> remaining(n);
    std::priority_queue<std::pair<double, uint32_t>> sinks;
    double joinCost = 0, joinReady = 0, joinEarned = 0;
    for (uint32_t i = 0; i < n; ++i) {
        work[i] *= ticks / total;
        if (join[i]) {
            joinCost += work[i];
            if (policy.enabled) joinEarned += earned[i];
            joinReady = std::max(joinReady, ready[i]);
            continue;
        }
        // Every movable member must reach a join through compute uses.
        if (succ[i].empty()) return {};
        remaining[i] = std::ranges::count_if(succ[i], [&](auto v) { return !join[v]; });
        subtree[i] = work[i];
        for (auto p : pred[i]) subtree[i] += subtree[p] / succ[p].size();
        if (!remaining[i]) sinks.emplace(subtree[i], i);
    }

    // Count each distinct published result once, even on a reconvergent path.
    // Reject unknown sizes and check the product before multiplying array extents.
    auto resultBytes = [&](uint32_t i) -> std::size_t {
        const auto res = graph.opResults(ops[i]);
        if (res.size() != 1 || graph.valueType(res.front()) == ValueType::String) return maxBytes + 1;
        const auto width = graph.valueWidth(res.front());
        if (width <= 0) return maxBytes + 1;
        std::size_t bytes = (static_cast<std::size_t>(width) + 7) / 8;
        for (auto dim : graph.valueShape(res.front())) {
            if (dim <= 0 || static_cast<std::size_t>(dim) > maxBytes / bytes) return maxBytes + 1;
            bytes *= static_cast<std::size_t>(dim);
        }
        return bytes;
    };

    struct Component {
        double cost = 0, release = 0, earned = 0;
        std::size_t values = 0, bytes = 0;
        uint32_t id = 0;
    };
    FanInCut best;
    std::vector<uint32_t> component(n), queue;
    std::vector<Component> pieces;
    queue.reserve(n);
    // Start at the whole anchored frontier. Peel sinks only, including
    // unary chains leading to deeper forks. Shared inputs bind the remaining
    // users into one component, so branches never depend on one another.
    const double residualLimit = (megaMode ? 0.68 : (hot ? 0.65 : 0.40)) * ticks;
    // A lone prefix only helps if it can execute while the join waits for
    // another input. No speedup is credited for serial work by itself.
    const std::size_t minWays = (hot || megaMode) && start > 120 ? 1 : 2;
    diag.anchored = joinCost / ticks;
    if (sinks.empty()) ++diag.dependent;
    if (policy.enabled && diag.earned < 0.75 * ticks &&
        diag.earned - joinEarned < 1.5 * policy.overhead(megaMode, minWays, minWays, minWays)) {
        ++diag.negative;
        return {};
    }
    const unsigned maxTrials = megaMode
        ? std::clamp<unsigned>(static_cast<unsigned>(n / 32), hot ? 96u : 64u, 256u)
        : (hot ? 48u : 24u);
    auto peelSink = [&](uint32_t u) {
        join[u] = 1;
        joinCost += work[u];
        if (policy.enabled) joinEarned += earned[u];
        joinReady = std::max(joinReady, ready[u]);
        for (auto p : pred[u])
            if (--remaining[p] == 0) sinks.emplace(subtree[p], p);
    };
    bool evaluate = true;
    for (unsigned trials = 0; !sinks.empty() && trials < maxTrials;) {
        if (joinCost > residualLimit) { ++diag.residual; break; }
        if (megaMode) {
            // Unwrap pure structural gather/assembly spines without burning BFS trial budget.
            while (!sinks.empty()) {
                const auto topU = sinks.top().second;
                if (!isStructuralSpineOp(graph.opKind(ops[topU])) || work[topU] > 0.02 * ticks ||
                    joinCost + work[topU] > residualLimit)
                    break;
                sinks.pop();
                peelSink(topU);
                if (pred[topU].size() >= 2 || (minWays == 1 && ready[topU] > 0))
                    evaluate = true;
            }
            if (sinks.empty() || joinCost > residualLimit) break;
        }
        if (!evaluate || sinks.size() < minWays) {
            const auto u = sinks.top().second;
            sinks.pop();
            peelSink(u);
            evaluate = pred[u].size() >= 2 || (minWays == 1 && ready[u] > 0);
            if (megaMode && evaluate) {
                // Fast-forward through lopsided deep priority-mux / glue spines before O(n) BFS.
                for (unsigned step = 0; step < 3 && !sinks.empty(); ++step) {
                    const auto [subW, nextU] = sinks.top();
                    if (subW <= 0.72 * std::max(1.0, ticks - joinCost) || work[nextU] > 0.004 * ticks ||
                        joinCost + work[nextU] > residualLimit)
                        break;
                    sinks.pop();
                    peelSink(nextU);
                }
            }
            continue;
        }
        evaluate = false;
        ++trials;
        pieces.clear();
        std::ranges::fill(component, UINT32_MAX);
        for (uint32_t i = 0; i < n; ++i) {
            if (join[i] || component[i] != UINT32_MAX) continue;
            auto& c = pieces.emplace_back();
            c.id = static_cast<uint32_t>(pieces.size() - 1);
            queue.clear();
            auto visit = [&](uint32_t v) {
                if (join[v] || component[v] != UINT32_MAX) return;
                component[v] = c.id;
                queue.push_back(v);
            };
            visit(i);
            for (std::size_t q = 0; q < queue.size(); ++q) {
                const auto v = queue[q];
                c.cost += work[v];
                if (policy.enabled) c.earned += earned[v];
                c.release = std::max(c.release, ready[v]);
                for (auto p : pred[v]) visit(p);
                for (auto s : succ[v]) visit(s);
                if (remaining[v] != succ[v].size()) {
                    ++c.values;
                    c.bytes += resultBytes(v);
                }
            }
        }
        for (const auto& c : pieces) diag.largest = std::max(diag.largest, c.cost);
        if (pieces.size() == 1) ++diag.single;
        if (pieces.size() < minWays) { ++diag.dependent; continue; }
        // Keep small or expensive-to-publish inputs local when the whole
        // frontier exceeds the interface budget. No partial component moves.
        std::ranges::stable_sort(pieces, std::greater{}, &Component::cost);
        std::size_t values = 0, bytes = 0;
        double residual = joinCost, release = joinReady, residualEarned = joinEarned;
        std::vector<uint8_t> bin(pieces.size());
        std::erase_if(pieces, [&](const Component& c) {
            if (!c.values || c.values > maxValues - values || c.bytes > maxBytes - bytes) {
                residual += c.cost;
                residualEarned += c.earned;
                ++diag.wide;
                release = std::max(release, c.release);
                return true;
            }
            values += c.values;
            bytes += c.bytes;
            return false;
        });
        if (residual > residualLimit) { ++diag.residual; continue; }
        for (std::size_t ways = minWays; ways <= std::min(maxWays, pieces.size()); ++ways) {
            // Schedule heavy pieces first. All inputs of a packed branch must
            // be ready before it starts. Charge one cross-lane wait on the
            // critical branch plus publication and extra dispatch overhead.
            std::array<double, 8> load{}, arrival{}, actual{};
            for (std::size_t j = 0; j < pieces.size(); ++j) {
                const auto& c = pieces[j];
                std::size_t b = j < ways ? j : 0;
                for (std::size_t l = 1; j >= ways && l < ways; ++l)
                    if (std::max(arrival[l], c.release) + load[l] < std::max(arrival[b], c.release) + load[b])
                        b = l;
                load[b] += c.cost;
                actual[b] += c.earned;
                arrival[b] = std::max(arrival[b], c.release);
                bin[c.id] = static_cast<uint8_t>(b + 1);
            }
            double last = 0;
            for (std::size_t l = 0; l < ways; ++l)
                last = std::max(last, arrival[l] + load[l]);
            // Inside one shared-L3 island, all values from branch b to join
            // share one task-completion atomic wait and contiguous storage lines.
            const double overhead = policy.overhead(megaMode, ways, values, bytes);
            const double gain = policy.gain(start, ticks, release, last, overhead, residual);
            if (policy.enabled) {
                double end = 0;
                for (std::size_t l = 0; l < ways; ++l)
                    end = std::max(end, arrival[l] + actual[l]);
                const double net = policy.gain(start, diag.earned, release, end, overhead, residualEarned);
                if (!diag.overhead || net > diag.net) {
                    diag.gross = policy.gain(start, diag.earned, release, end, 0, residualEarned);
                    diag.overhead = overhead;
                    diag.net = net;
                }
                if (net <= 0 || gain <= 0) { ++diag.negative; continue; }
                if (gain < policy.margin(hot, megaMode, false)) { ++diag.margin; continue; }
            }
            if ((values > 8 || bytes > 128) && gain < policy.margin(hot, megaMode, true)) {
                ++diag.wideMargin;
                continue;
            }
            if (gain <= best.gain) continue;
            best.gain = gain;
            best.ways = ways;
            best.branch.resize(n);
            for (uint32_t i = 0; i < n; ++i)
                best.branch[i] = join[i] ? 0 : bin[component[i]];
        }
    }
    return best;
}

std::vector<uint32_t> splitGiantEventNodes(const Graph& graph, const Schedule& schedule,
                                           const EffectAggregation& aggregation,
                                           EventNodeOwnership& ownership, const guide::Model* costModel,
                                           Dag& dag, std::span<const CensusNode> order,
                                           const EventAnalysis& analysis)
{
    const bool sinkSplit = sinkSplitEnabled();
    const bool r2Split = treeR2SplitEnabled();
    const bool megaCone = megaConeEnabled();
    const auto rawSplitWays = core::generationSize("w13-tree-split", 0);
    const auto splitWays = std::min<std::size_t>(4, rawSplitWays);
    if (splitWays < 2 || !schedule.stateCut || !schedule.stateCut->hierarchical ||
        order.size() != ownership.representatives.size()) return {};

    const auto begin = std::chrono::steady_clock::now();
    const auto& cut = *schedule.stateCut;
    const auto ways = std::min<std::size_t>(splitWays, cut.lanesPerIsland);
    if (ways < 2) return {};
    const auto megaWays = megaCone && rawSplitWays >= 4
        ? std::min<std::size_t>({std::size_t(8), kMegaMaxWays, std::size_t(cut.lanesPerIsland)})
        : ways;
    const auto p = cut.islandCount;
    const StaticSplitPolicy policy(cut.staticPredef.get());
    const double hotTicks = core::generationOption("w13-tree-min-ticks")
        ? core::generationSize("w13-tree-min-ticks", 600) : 600 * policy.rho;
    const double minTicks = core::generationOption("w13-tree-min-ticks")
        ? core::generationSize("w13-tree-min-ticks", 1400) : 1400 * policy.rho;
    const bool debug = core::generationFlag("mtask-debug");
    const auto maxValues = std::min<std::size_t>(16, core::generationSize("w13-tree-max-values", 16));
    const auto maxBytes = std::min<std::size_t>(256, core::generationSize("w13-tree-max-bytes", 256));
    const auto megaMaxValues = kMegaMaxValues;
    const auto megaMaxBytes = kMegaMaxBytes;
    const std::size_t taskBudget = (megaCone ? 36 : 24) * std::size_t(p);

    std::unordered_set<uint32_t> decodeRowOps;
    if (megaCone) {
        for (const auto& fam : schedule.decodeFamilies) {
            if (const auto inDef = graph.valueDef(fam.input)) decodeRowOps.insert(inDef.index);
            for (const auto& row : fam.rows) decodeRowOps.insert(row.operation.index);
        }
    }

    const auto initialN = order.size();
    std::vector<uint32_t> groups(initialN, 0);
    std::unordered_map<uint32_t, std::size_t> groupBranchCount;
    std::vector<std::size_t> added(p);
    std::array<std::size_t, 9> counts{};
    std::size_t sinkSplits = 0;
    std::size_t round2Splits = 0;
    uint32_t nextGroup = 1;
    const unsigned maxRounds = r2Split ? 2u : 1u;

    for (unsigned round = 0; round < maxRounds; ++round) {
        std::vector<CensusNode> curOrder;
        if (round == 0) curOrder.assign(order.begin(), order.end());
        else curOrder = dag.topologicalOrder();
        const auto curN = ownership.representatives.size();
        if (curOrder.size() != curN) break;

        // Before lane assignment, estimate input readiness and slack on the current
        // event DAG, including WAR, writer and effect ordering constraints.
        std::vector<std::vector<OperationId>> nodeOps(curN);
        for (auto op : schedule.units) {
            const auto u = ownership.ownerByOp[op.index];
            if (u < curN) nodeOps[u].push_back(op);
        }
        std::vector<double> start(curN), finish(curN), tail(curN), islandCP(p);
        std::vector<uint32_t> island(curN);
        for (auto u : curOrder) {
            island[u] = cut.operation[ownership.representatives[u].index];
            const auto [ticks, _] = estimateClusterLiveTicks(graph, nodeOps[u], costModel, megaCone, cut.staticPredef.get());
            finish[u] = start[u] + ticks;
            for (auto arc : dag.outgoing[u]) start[arc.to] = std::max(start[arc.to], finish[u]);
            if (island[u] < p) islandCP[island[u]] = std::max(islandCP[island[u]], finish[u]);
        }
        const double meanCP = std::accumulate(islandCP.begin(), islandCP.end(), 0.0) / std::max(1u, p);
        struct Candidate {
            CensusNode node;
            double priority;
            bool hot;
        };
        std::vector<Candidate> candidates;
        std::vector<double> peak(p), peakSink(p), peakGain(p);
        std::vector<std::size_t> considered(p);
        for (auto it = curOrder.rbegin(); it != curOrder.rend(); ++it) {
            const auto u = *it;
            for (auto arc : dag.outgoing[u])
                tail[u] = std::max(tail[u], finish[arc.to] - start[arc.to] + tail[arc.to]);
            const double ticks = finish[u] - start[u];
            const auto c = island[u];
            if (c >= p || nodeOps[u].size() < 16) continue;
            if (!sinkSplit && u < aggregation.nodes.size()) continue;
            if (!megaCone && ownership.decodeFamilyByNode[u] != kNoCensusNode) continue;
            if (round > 0 && (groups[u] == 0 || nodeOps[u].size() < 512 ||
                              ticks < std::max<double>(1100.0 * policy.rho, hotTicks)))
                continue;
            const double ratio = islandCP[c] / std::max(1.0, meanCP);
            const bool hot = ratio > 1.0;
            peak[c] = std::max(peak[c], ticks);
            if (u < aggregation.nodes.size()) peakSink[c] = std::max(peakSink[c], ticks);
            if (ticks < (hot ? hotTicks : minTicks)) continue;
            const double slack = std::max(0.0, islandCP[c] - finish[u] - tail[u]);
            const double boost = ratio * ratio;
            candidates.push_back({u, ticks * boost / (1.0 + slack / ticks), hot});
        }
        std::ranges::stable_sort(candidates, std::greater{}, [](const Candidate& c) {
            return std::pair{c.hot, c.priority};
        });

        std::vector<CensusNode> joins;
        std::vector<uint8_t> expectWar;
        for (const auto& candidate : candidates) {
            const auto u = candidate.node;
            const auto c = island[u];
            const auto& ops = nodeOps[u];
            const auto ticks = finish[u] - start[u];
            const bool isMega = megaCone && (ticks >= 1400.0 * policy.rho || ops.size() >= 1800);
            const bool exposed = candidate.hot;
            const std::size_t maxPerIsland = megaCone ? (exposed ? 72 : 36) : (exposed ? 48 : 24);
            if (added[c] >= maxPerIsland || (groups.size() - initialN) >= taskBudget) continue;

            const std::size_t targetMaxWays = (isMega && (ticks >= 2200.0 * policy.rho || ops.size() >= 3600)) ? megaWays : ways;
            std::size_t groupBudget = targetMaxWays;
            if (groups[u] != 0) {
                const auto curProducers = groupBranchCount[groups[u]];
                if (curProducers >= megaWays) continue;
                groupBudget = std::min(groupBudget, megaWays - curProducers);
            }
            const auto budget = std::min({groupBudget, maxPerIsland - added[c],
                                          taskBudget - (groups.size() - initialN)});
            if (budget < 2) continue;
            if (!std::ranges::all_of(ops, [&](OperationId op) { return cut.operation[op.index] == c; }))
                continue;
            const bool deep = candidate.hot && ticks >= 2000 * policy.rho;
            ++considered[c];
            const std::size_t effMaxValues = isMega ? megaMaxValues : std::min<std::size_t>(maxValues, deep ? 16 : 8);
            const std::size_t effMaxBytes = isMega ? megaMaxBytes : std::min<std::size_t>(maxBytes, deep ? 256 : 128);
            const auto resolveDirect = [&](OperationId def) { return ownership.ownerByOp[def.index]; };
            SplitDiagnostics diag;
            const auto plan = findFanInCut(graph, analysis, ops, ownership.representatives[u], u, resolveDirect,
                                           finish, start[u], ticks, budget, effMaxValues, effMaxBytes,
                                           cut.staticPredef.get(), diag, candidate.hot, isMega, megaCone ? &decodeRowOps : nullptr, nullptr);
            if (debug && policy.enabled) diag.log(c, u, policy.rho);
            peakGain[c] = std::max(peakGain[c], plan.gain);
            const double threshold = policy.enabled ? policy.margin(candidate.hot, isMega, false) : (candidate.hot || isMega)
                ? std::min(180.0, 0.30 * hotTicks)
                : std::min(250.0, 0.30 * minTicks);
            if (!plan.ways || plan.gain < threshold) continue;
            const auto base = ownership.representatives.size();
            if (base + plan.ways > kNoCensusNode) break;
            if (round == 0) sinkSplits += u < aggregation.nodes.size();
            else ++round2Splits;
            joins.insert(joins.end(), plan.ways, u);
            if (debug) {
                expectWar.resize(joins.size());
                std::unordered_set<OperationId, OperationIdHash> writes;
                for (auto op : ops)
                    if (isWrite(graph.opKind(op))) writes.insert(stateDeclaration(graph, op));
                for (std::size_t i = 0; i < ops.size(); ++i)
                    if (plan.branch[i] && isRead(graph.opKind(ops[i])) &&
                        writes.contains(stateDeclaration(graph, ops[i])))
                        expectWar[base - curN + plan.branch[i] - 1] = 1;
            }
            const uint32_t grp = groups[u] ? groups[u] : nextGroup++;
            groups[u] = grp;
            groups.insert(groups.end(), plan.ways, grp);
            groupBranchCount[grp] += plan.ways;
            ownership.representatives.resize(base + plan.ways);
            ownership.decodeFamilyByNode.resize(base + plan.ways, kNoCensusNode);
            for (std::size_t i = 0; i < ops.size(); ++i) {
                if (!plan.branch[i]) continue;
                const auto node = static_cast<CensusNode>(base + plan.branch[i] - 1);
                ownership.ownerByOp[ops[i].index] = node;
                ownership.representatives[node] = ops[i]; // last in SSA order
            }
            if (plan.ways < counts.size()) ++counts[plan.ways];
            added[c] += plan.ways;
        }
        if (debug && round == 0) {
            for (uint32_t c = 0; c < p; ++c)
                std::fprintf(stderr, "  [isl %u tree] cp=%.0f peak=%.0f peakSink=%.0f candidates=%zu bestGain=%.0f\n",
                             c, islandCP[c], peak[c], peakSink[c], considered[c], peakGain[c]);
        }
        if (groups.size() == curN) break;

        // All effect owners (including writer/call ordering endpoints) are
        // unchanged. Rebuild from the final operation owners, including users
        // outside the cuts. Coalescing ORs data/pureData and WAR on a branch
        // feeding a write of the same state. The only new internal arcs point
        // branch -> join, so contracting each group recovers the old DAG.
        auto split = buildDag(graph, analysis, aggregation, ownership.ownerByOp, groups.size(), nullptr,
                              schedule.eventContract || schedule.exactWakeSources, &cut);
        split.coalesce();
        if (debug) {
            // Several new arcs can project onto one original pair in this round.
            const auto project = [&](CensusNode u) { return u < curN ? u : joins[u - curN]; };
            Dag projected(curN);
            for (CensusNode u = 0; u < split.outgoing.size(); ++u) {
                bool feedsJoin = false;
                for (const auto arc : split.outgoing[u]) {
                    const auto v = project(arc.to);
                    if (project(u) == v) {
                        if (u < curN || arc.to != v || !(arc.kinds & data))
                            throw std::logic_error("Invalid internal fan-in cut edge");
                        if (expectWar[u - curN] && !(arc.kinds & readBeforeWrite))
                            throw std::logic_error("Missing fan-in read-before-write dependency");
                        feedsJoin = true;
                    } else {
                        projected.add(project(u), v, arc.kinds);
                    }
                }
                if (u >= curN && !feedsJoin)
                    throw std::logic_error("Missing fan-in cut publication");
            }
            projected.coalesce();
            for (CensusNode u = 0; u < curN; ++u)
                if (!std::ranges::equal(projected.outgoing[u], dag.outgoing[u], [](Arc a, Arc b) {
                        return a.to == b.to && a.kinds == b.kinds;
                    }))
                    throw std::logic_error("Changed dependency mask after fan-in cut");
        }
        dag = std::move(split);
    }

    if (debug) {
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        std::fprintf(stderr,
                     "[w13-tree-split] ways=%zu/%zu groups(2/3/4/5/6)=%zu/%zu/%zu/%zu/%zu prefixes=%zu sinkSplits=%zu r2Splits=%zu time=%.3fs isl=[",
                     ways, megaWays, counts[2], counts[3], counts[4], counts[5], counts[6],
                     counts[1], sinkSplits, round2Splits, seconds);
        for (uint32_t c = 0; c < p; ++c) std::fprintf(stderr, "%s%zu", c ? "," : "", added[c]);
        std::fprintf(stderr, "]\n");
    }
    if (groups.size() == initialN) return {};
    return groups;
}

void splitPostB1MegaClusters(const Graph& graph, Schedule& schedule,
                             const EffectAggregation& aggregation,
                             EventNodeOwnership& ownership, const guide::Model* costModel,
                             Dag& dag, EventClusters& clusters, std::vector<uint32_t>& lanes,
                             std::vector<uint32_t>& splitGroups, std::span<const OperationId> nba,
                             const EventAnalysis& analysis)
{
    if (!hierMegaBoxGuardEnabled(schedule) || !postB1SplitEnabled() || lanes.empty()) return;
    const auto rawSplitWays = core::generationSize("w13-tree-split", 0);
    const auto& cut = *schedule.stateCut;
    const auto maxWays = std::min<std::size_t>({
        rawSplitWays >= 4 ? kMegaMaxWays : std::size_t(4),
        std::size_t(8), std::size_t(cut.lanesPerIsland)});
    if (maxWays < 2) return;

    const auto oldSize = dag.leaders.size();
    const uint64_t maxBoxEmissionCost = kMaxBoxEmissionCost;
    const StaticSplitPolicy policy(cut.staticPredef.get());
    const double hotTicks = core::generationOption("w13-tree-min-ticks")
        ? core::generationSize("w13-tree-min-ticks", 600) : 600 * policy.rho;
    const auto megaMaxValues = kMegaMaxValues;
    const auto megaMaxBytes = kMegaMaxBytes;
    const bool debug = core::generationFlag("mtask-debug");

    std::vector<std::vector<OperationId>> leaderOps(oldSize);
    for (auto op : schedule.units) {
        if (op.index >= ownership.ownerByOp.size()) continue;
        const auto u = ownership.ownerByOp[op.index];
        if (u == kNoCensusNode) continue;
        const auto leader = dag.owner(u);
        if (leader < oldSize) leaderOps[leader].push_back(op);
    }

    for (CensusNode u = 0; u < oldSize; ++u) {
        if (dag.leaders[u] != u) dag.outgoing[u].clear();
        else dag.coalesce(u);
    }
    auto topo = dag.topologicalOrder();
    if (topo.size() != oldSize) return;
    std::erase_if(topo, [&](CensusNode u) { return dag.leaders[u] != u; });

    std::vector<double> start(oldSize), finish(oldSize);
    std::vector<uint64_t> emitCosts(oldSize);
    bool anyCandidate = false;
    for (auto u : topo) {
        const auto [ticks, eCost] = estimateClusterLiveTicks(graph, leaderOps[u], costModel, true, cut.staticPredef.get());
        emitCosts[u] = eCost;
        finish[u] = start[u] + ticks;
        for (auto arc : dag.outgoing[u]) start[arc.to] = std::max(start[arc.to], finish[u]);
        const bool alreadySplit = u < splitGroups.size() && splitGroups[u] != 0;
        if (!alreadySplit && eCost > maxBoxEmissionCost && ticks >= static_cast<double>(hotTicks) &&
            leaderOps[u].size() >= 512)
            anyCandidate = true;
    }
    if (!anyCandidate) return;

    std::unordered_set<uint32_t> decodeRowOps;
    for (const auto& fam : schedule.decodeFamilies) {
        if (const auto inDef = graph.valueDef(fam.input)) decodeRowOps.insert(inDef.index);
        for (const auto& row : fam.rows) decodeRowOps.insert(row.operation.index);
    }
    const auto phaseVisible = phasePublications(graph, schedule, nba);

    if (splitGroups.size() < oldSize) splitGroups.resize(oldSize, 0);
    uint32_t nextGroup = 1;
    for (auto g : splitGroups) nextGroup = std::max(nextGroup, g + 1);

    const auto p = cut.islandCount;
    std::vector<std::size_t> postAdded(p);
    std::vector<CensusNode> joins;
    std::vector<uint8_t> expectWar;
    std::size_t splitClusters = 0;

    for (auto u : topo) {
        if (splitGroups[u] != 0 || emitCosts[u] <= maxBoxEmissionCost) continue;
        const auto& ops = leaderOps[u];
        const double ticks = finish[u] - start[u];
        if (ops.size() < 512 || ticks < static_cast<double>(hotTicks)) continue;
        const auto c = lanes[u];
        if (c >= p || postAdded[c] + 2 > 24) continue;
        if (!std::ranges::all_of(ops, [&](OperationId op) { return cut.operation[op.index] == c; }))
            continue;
        const auto budget = std::min<std::size_t>(maxWays, 24 - postAdded[c]);
        if (budget < 2) continue;

        const auto resolveLeader = [&](OperationId def) -> CensusNode {
            const auto raw = ownership.ownerByOp[def.index];
            return raw == kNoCensusNode ? kNoCensusNode : dag.owner(raw);
        };
        const OperationId rootOp = std::ranges::find(ops, ownership.representatives[u]) != ops.end()
            ? ownership.representatives[u]
            : ops.back();
        SplitDiagnostics diag;
        const auto plan = findFanInCut(graph, analysis, ops, rootOp, u, resolveLeader,
                                       finish, start[u], ticks, budget, megaMaxValues, megaMaxBytes,
                                       cut.staticPredef.get(), diag, true, true, &decodeRowOps, &phaseVisible);
        if (debug && policy.enabled) diag.log(c, u, policy.rho);
        const double threshold = policy.enabled ? policy.margin(true, true, false) : std::min(180.0, 0.30 * hotTicks);
        if (!plan.ways || plan.gain < threshold) continue;
        const auto base = ownership.representatives.size();
        if (base + plan.ways > kNoCensusNode) break;

        joins.insert(joins.end(), plan.ways, u);
        if (debug) {
            expectWar.resize(joins.size());
            std::unordered_set<OperationId, OperationIdHash> writes;
            for (auto op : ops)
                if (isWrite(graph.opKind(op))) writes.insert(stateDeclaration(graph, op));
            for (std::size_t i = 0; i < ops.size(); ++i)
                if (plan.branch[i] && isRead(graph.opKind(ops[i])) &&
                    writes.contains(stateDeclaration(graph, ops[i])))
                    expectWar[base - oldSize + plan.branch[i] - 1] = 1;
        }

        const uint32_t grp = nextGroup++;
        splitGroups[u] = grp;
        splitGroups.insert(splitGroups.end(), plan.ways, grp);
        ownership.representatives[u] = rootOp;
        if (!clusters.roots.empty()) clusters.roots[u] = 1;
        ownership.representatives.resize(base + plan.ways);
        ownership.decodeFamilyByNode.resize(base + plan.ways, kNoCensusNode);
        for (std::size_t w = 0; w < plan.ways; ++w) {
            const auto node = static_cast<CensusNode>(base + w);
            dag.leaders.push_back(node);
            lanes.push_back(c);
            finish.push_back(finish[u]);
            clusters.events.push_back(clusters.events[u]);
            if (!clusters.roots.empty()) clusters.roots.push_back(1);
        }
        for (std::size_t i = 0; i < ops.size(); ++i) {
            if (!plan.branch[i]) {
                ownership.ownerByOp[ops[i].index] = u;
                continue;
            }
            const auto node = static_cast<CensusNode>(base + plan.branch[i] - 1);
            ownership.ownerByOp[ops[i].index] = node;
            ownership.representatives[node] = ops[i];
        }
        postAdded[c] += plan.ways;
        ++splitClusters;
        if (schedule.partitionMetrics.eventContraction)
            schedule.partitionMetrics.eventContraction->supernodes += plan.ways;
    }

    if (joins.empty()) return;

    const auto newSize = dag.leaders.size();
    std::vector<CensusNode> leaderByOp(ownership.ownerByOp.size(), kNoCensusNode);
    for (std::size_t idx = 0; idx < ownership.ownerByOp.size(); ++idx) {
        const auto raw = ownership.ownerByOp[idx];
        if (raw != kNoCensusNode) leaderByOp[idx] = dag.owner(raw);
    }
    auto postDag = buildDag(graph, analysis, aggregation, leaderByOp, newSize, nullptr,
                            schedule.eventContract || schedule.exactWakeSources, &cut);
    // Remap retired EffectAggregation targets BEFORE coalescing.
    postDag.leaders = std::move(dag.leaders);
    for (CensusNode u = 0; u < newSize; ++u)
        if (postDag.leaders[u] != u && !postDag.outgoing[u].empty())
            postDag.merge(u, postDag.owner(u));
    postDag.coalesce();

    if (debug) {
        const auto project = [&](CensusNode u) { return u < oldSize ? u : joins[u - oldSize]; };
        Dag projected(oldSize);
        for (CensusNode u = 0; u < newSize; ++u) {
            if (postDag.leaders[u] != u) continue;
            bool feedsJoin = false;
            for (const auto arc : postDag.outgoing[u]) {
                const auto v = project(arc.to);
                if (project(u) == v) {
                    if (u < oldSize || arc.to != v || !(arc.kinds & data))
                        throw std::logic_error("Invalid internal post-B1 fan-in cut edge");
                    if (expectWar[u - oldSize] && !(arc.kinds & readBeforeWrite))
                        throw std::logic_error("Missing post-B1 fan-in read-before-write dependency");
                    feedsJoin = true;
                } else {
                    projected.add(project(u), v, arc.kinds);
                }
            }
            if (u >= oldSize && !feedsJoin)
                throw std::logic_error("Missing post-B1 fan-in cut publication");
        }
        projected.coalesce();
        for (CensusNode u = 0; u < oldSize; ++u) {
            if (postDag.leaders[u] != u) continue;
            if (!std::ranges::equal(projected.outgoing[u], dag.outgoing[u], [](Arc a, Arc b) {
                    return a.to == b.to && a.kinds == b.kinds;
                }))
                throw std::logic_error("Changed dependency mask after post-B1 fan-in cut");
        }
        std::fprintf(stderr, "[w15b-post-b1-split] clusters=%zu added=%zu\n", splitClusters, joins.size());
    }
    dag = std::move(postDag);
}

struct EventPlanning {
    const Graph& graph;
    Schedule& schedule;
    std::size_t threads;
    const guide::Model& model;
    const guide::Model* jointModel = nullptr;
    EventAnalysis& analysis;
    const EffectAggregation& aggregation;
    EventNodeOwnership& ownership;
    Dag& dag;
    std::span<const CensusNode> order;
    std::span<const OperationId> nba;
    std::vector<uint32_t>& splitGroups;

    EventClusters contract(auto& policy) const
    {
        if (!schedule.eventContract) {
            auto events = collectNodeEvents(graph, schedule, analysis, aggregation, ownership, dag, order, nba);
            return {std::move(events), NodeEvents(analysis), {}};
        }
        auto& metrics = schedule.partitionMetrics.eventContraction.emplace();
        metrics.baselinePeakRssKiB = processPeakRssKiB();
        const auto start = std::chrono::steady_clock::now();
        NodeEvents lattice(analysis);
        auto external = collectExternalDemands(graph, schedule, analysis, ownership, lattice, nba);
        EventContraction contraction(policy, dag, lattice, aggregation, std::move(external), order,
                                     model.sampleCount() == 0);
        contraction.run(order, metrics, graph, schedule, analysis, ownership, nba, threads, jointModel);
        metrics.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        metrics.peakRssKiB = processPeakRssKiB();
        return {contraction.takeEvents(), std::move(lattice), contraction.takeRoots()};
    }

    EventPricing price(const EventClusters& clusters, bool bundleRegisterWakes) const
    {
        EventPricing pricing{.folded = model};
        if (model.sampleCount() && schedule.capacity == 1)
            guide::foldEventNeeds(pricing.folded, graph, analysis, schedule.units);
        if (model.sampleCount() && schedule.capacity > 1) {
            std::vector<EventId> domains;
            domains.reserve(schedule.units.size());
            for (const auto op : schedule.units) {
                const auto node = dag.owner(ownership.ownerByOp[op.index]);
                const auto* annotation = analysis.find(op);
                const auto own = annotation->selfEvent ? annotation->selfEvent : annotation->userEvent;
                domains.push_back(node == kNoCensusNode ? own : clusters.events[node]);
            }
            guide::foldEventNeeds(pricing.folded, graph, analysis, schedule.units, {clusters.lattice.domains(), domains});
        }
        pricing.start = std::chrono::steady_clock::now();
        if (schedule.capacity > 1) {
            pricing.phaseValues = phasePublications(graph, schedule, nba);
            if (schedule.exactWakeSources && !model.sampleCount()) {
                pricing.structural.emplace(graph, schedule, ownership, dag, analysis, pricing.phaseValues,
                                           bundleRegisterWakes, threads);
                pricing.savings = singleReaderValues(graph, schedule, analysis, ownership, dag, nba);
            }
        }
        return pricing;
    }

    std::vector<uint32_t> originalOrder() const
    {
        std::vector<uint32_t> positions(dag.leaders.size(), UINT32_MAX);
        for (uint32_t index = 0; index < schedule.units.size(); ++index) {
            const auto node = ownership.ownerByOp[schedule.units[index].index];
            if (node == kNoCensusNode) continue;
            const auto leader = dag.owner(node);
            positions[leader] = std::min(positions[leader], index);
        }
        return positions;
    }

    void checkOrder(std::span<const CensusNode> sequence) const
    {
        const auto expected = schedule.partitionMetrics.eventContraction ?
            schedule.partitionMetrics.eventContraction->supernodes : order.size();
        if (sequence.size() != expected)
            throw std::logic_error("Event cluster DAG contains a dependency cycle");
    }

    void packIntervals(std::vector<CensusNode>& sequence, EventClusters& clusters,
                       EventPricing& pricing, std::span<const uint32_t> lanes) const
    {
        auto& metrics = schedule.partitionMetrics.eventPacking.emplace();
        metrics.clusters = sequence.size();
        metrics.b2Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - pricing.start).count();
        metrics.b2PeakRssKiB = processPeakRssKiB();
        const auto start = std::chrono::steady_clock::now();
        sequence = packEventClusters(graph, schedule, analysis, ownership, dag, sequence, clusters.events,
                                     clusters.lattice, clusters.roots, lanes, pricing.phaseValues, pricing.cost(),
                                     metrics, pricing.folded, splitGroups);
        if (!model.sampleCount()) orderSimilarBoxes(graph, schedule, ownership, dag, clusters.events, sequence);
        metrics.b3Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        metrics.b3PeakRssKiB = processPeakRssKiB();
    }

    void publish(std::span<const CensusNode> sequence, const EventClusters& clusters,
                 const guide::Model& folded) const
    {
        publishEventBoxes(graph, schedule, analysis, aggregation, ownership, dag, sequence,
                          clusters.events, clusters.lattice, nba, clusters.roots, splitGroups);
        buildBoundaries(graph, schedule, threads);
        if (model.sampleCount())
            schedule.partitionMetrics.eventGuide = summarizeGuide(schedule, folded, model);
    }

    void planSerial() const
    {
        SerialEventPlan plan;
        auto clusters = contract(plan);
        auto pricing = price(clusters, plan.bundleRegisterWakes);
        auto sequence = orderEventNodes(dag, clusters.events, originalOrder(), pricing.savings, pricing.cost());
        checkOrder(sequence);
        if (schedule.capacity > 1) packIntervals(sequence, clusters, pricing, {});
        publish(sequence, clusters, pricing.folded);
    }

    void planParallel() const
    {
        ParallelEventPlan plan(graph, schedule, ownership, dag, splitGroups);
        auto clusters = contract(plan);
        const guide::Model* treeCostModel = jointModel ? jointModel : (model.sampleCount() ? &model : nullptr);
        splitPostB1MegaClusters(graph, schedule, aggregation, ownership, treeCostModel, dag, clusters,
                                plan.lanes, splitGroups, nba, analysis);
        auto pricing = price(clusters, plan.bundleRegisterWakes);
        auto sequence = orderEventNodes(dag, clusters.events, originalOrder(), pricing.savings, pricing.cost());
        checkOrder(sequence);
        if (!plan.lanes.empty())
            std::ranges::stable_sort(sequence, {}, [&](auto node) { return plan.lanes[node]; });
        else if (schedule.cacheGroups == 2 && schedule.capacity > 1 && !model.sampleCount())
            groupParallelRegions(dag, sequence);
        if (schedule.capacity > 1) packIntervals(sequence, clusters, pricing, plan.lanes);
        publish(sequence, clusters, pricing.folded);
        // NOTE: partitionGraph() invokes planStateWorkers(graph, schedule, guidePtr) or
        // applySelectiveNba + planMTasks(graph, schedule, guidePtr) immediately after partitionEventNodes().
    }
};
}

void partitionEventNodes(const Graph& graph, Schedule& schedule, std::size_t threads,
                         const guide::Model& model, std::ostream* semanticOwnership,
                         const guide::Model* jointActivityModel)
{
    if (schedule.capacity == 0)
        throw std::invalid_argument("Stage-two event-two-layer requires positive capacity");
    if (schedule.simThreads == 1 && schedule.stateCut)
        throw std::invalid_argument("State cuts require multiple simulation threads");
    if (schedule.simThreads == 1 && schedule.cacheGroups != 1)
        throw std::invalid_argument("Cache groups must divide simulation threads");
    const auto identities = collectDetectorIdentities(graph);
    auto analysis = analyzeEvents(graph, schedule.cones, &identities);
    std::optional<WriterGroups> writers;
    std::deque<std::vector<OperationId>> pending(1);
    if (schedule.demand) {
        pending.front() = schedule.demand->writers;
        std::ranges::sort(pending.front(), {}, &OperationId::index);
    }
    const auto byIndices = [](const auto& left, const auto& right) {
        return std::ranges::lexicographical_compare(left, right, {}, &OperationId::index, &OperationId::index);
    };
    std::set<std::vector<OperationId>, decltype(byIndices)> tried;
    // Try the combined suffix extension first, retaining single-writer
    // alternatives for backtracking. Every candidate must pass the DAG check.
    while (!pending.empty()) {
        auto nba = std::move(pending.front());
        pending.pop_front();
        auto aggregation = collectEffectAggregation(graph, schedule.cones, analysis, nullptr, nba,
                                                    semanticOwnership != nullptr, schedule.simThreads,
                                                    schedule.threadsDpi, schedule.stateCut.get());
        auto ownership = formEventNodes(graph, schedule, analysis, aggregation, nba);
        const guide::Model* treeCostModel = jointActivityModel ? jointActivityModel
                                                               : (model.sampleCount() ? &model : nullptr);
        auto prepareDag = [&](const EffectAggregation& agg, EventNodeOwnership& own) {
            auto dag = buildDag(graph, analysis, agg, own.ownerByOp, own.representatives.size(), nullptr,
                                schedule.eventContract || schedule.exactWakeSources, schedule.stateCut.get());
            dag.coalesce();
            auto order = dag.topologicalOrder();
            auto groups = splitGiantEventNodes(graph, schedule, agg, own, treeCostModel, dag, order, analysis);
            if (!groups.empty()) order = dag.topologicalOrder();
            return std::tuple{std::move(dag), std::move(order), std::move(groups)};
        };
        auto [dag, order, splitGroups] = prepareDag(aggregation, ownership);
        if (order.size() != dag.outgoing.size()) {
            if (!writers)
                writers = collectWriterGroups(graph, schedule);
            for (auto& extended : extendNba(graph, dag, order, ownership.ownerByOp, *writers, nba)) {
                if (!tried.insert(extended).second)
                    continue;
                if (extended.size() > nba.size() + 1)
                    pending.push_front(std::move(extended));
                else
                    pending.push_back(std::move(extended));
            }
            continue;
        }
        // P3A-1: Optional Pre-B3 low-fanout WAR seed (multi-CCD only; mandatory DAG preserved as rollback).
        if (auto seeds = selectPreB3WarSeeds(graph, schedule, aggregation, ownership, dag, order, nba, model);
            !seeds.empty()) {
            auto seededNba = nba;
            seededNba.insert(seededNba.end(), seeds.begin(), seeds.end());
            std::ranges::sort(seededNba, {}, &OperationId::index);
            seededNba.erase(std::unique(seededNba.begin(), seededNba.end()), seededNba.end());
            auto seededAgg = collectEffectAggregation(graph, schedule.cones, analysis, nullptr, seededNba,
                                                      semanticOwnership != nullptr, schedule.simThreads,
                                                      schedule.threadsDpi, schedule.stateCut.get());
            auto seededOwn = formEventNodes(graph, schedule, analysis, seededAgg, seededNba);
            auto [seededDag, seededOrder, seededSplit] = prepareDag(seededAgg, seededOwn);
            if (seededOrder.size() == seededDag.outgoing.size()) {
                nba = std::move(seededNba);
                aggregation = std::move(seededAgg);
                ownership = std::move(seededOwn);
                splitGroups = std::move(seededSplit);
                dag = std::move(seededDag);
                order = std::move(seededOrder);
            }
        }
        if (semanticOwnership)
            writeEventNodeOwnership(*semanticOwnership, graph, analysis, aggregation, ownership,
                                    schedule.decodeFamilies, nba);
        const EventPlanning planner{graph, schedule, threads, model, jointActivityModel, analysis, aggregation,
                                    ownership, dag, order, nba, splitGroups};
        if (schedule.simThreads == 1) planner.planSerial();
        else planner.planParallel();
        return;
    }
    throw std::invalid_argument("Event partition dependency cycle has no legal writer suffix in " + graph.symbol());
}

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
    DagEvidence evidence(effectCount, representatives.size());
    auto dag = buildDag(graph, analysis, aggregation, owners, representatives.size(), &evidence);
    const auto nodeCount = representatives.size();
    auto& [candidates, readExamples, stateReaders, crossValues, writeEffectCount] = evidence;
    const auto opOwner = [&](OperationId operation) {
        return operation ? owners[operation.index] : kNoCensusNode;
    };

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
