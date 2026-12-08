#include "transform/grhsim-partition/agenda.hpp"

#include "structure-phases.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <limits>
#include <queue>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace wolvrix::lib::transform::partition {
namespace {

using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

using Operations = std::unordered_set<OperationId, OperationIdHash>;
using Publications = std::unordered_map<ValueId, ValueId, ValueIdHash>;
using StateId = std::size_t;
inline constexpr StateId noState = std::numeric_limits<StateId>::max();

struct OperationOrder {
    std::vector<OperationId> all;
    std::vector<OperationId> effects;
};

std::span<const ValueId> computeOperands(const Graph& graph, OperationId operation)
{
    const auto operands = graph.opOperands(operation);
    return isDelayedDisplay(graph, operation) ? operands.first(2) : operands;
}

OperationOrder operationOrder(const Graph& graph, bool includeAll = true)
{
    const auto operations = graph.operations();
    const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    enum class Visit : uint8_t { Unseen, Pending, Finished };
    std::vector<Visit> visited(static_cast<std::size_t>(maxIndex) + 1);
    std::vector<OperationId> external;
    for (const auto operation : operations) {
        if (operationEffect(graph, operation) == OpEffect::External)
            external.push_back(operation);
    }

    struct Frame {
        OperationId operation;
        std::size_t nextOperand = 0;
    };
    std::vector<Frame> stack;
    OperationOrder order;
    if (includeAll)
        order.all.reserve(operations.size());
    order.effects.reserve(external.size());
    const auto visit = [&](OperationId root) {
        if (visited[root.index] != Visit::Unseen)
            return;
        visited[root.index] = Visit::Pending;
        stack.push_back({root});
        while (!stack.empty()) {
            auto& frame = stack.back();
            const auto operands = computeOperands(graph, frame.operation);
            if (frame.nextOperand < operands.size()) {
                const auto producer = graph.valueDef(operands[frame.nextOperand++]);
                if (!producer)
                    continue;
                auto& producerVisit = visited[producer.index];
                if (producerVisit == Visit::Unseen) {
                    producerVisit = Visit::Pending;
                    stack.push_back({producer});
                } else if (producerVisit == Visit::Pending) {
                    throw std::invalid_argument("SSA cycle at " + graph.operationDisplayName(producer));
                }
            } else {
                visited[frame.operation.index] = Visit::Finished;
                if (includeAll)
                    order.all.push_back(frame.operation);
                if (operationEffect(graph, frame.operation) == OpEffect::External)
                    order.effects.push_back(frame.operation);
                stack.pop_back();
            }
        }
    };
    // Preserve checkpoint effect order wherever SSA does not force an earlier producer.
    for (const auto operation : external)
        visit(operation);
    if (includeAll)
        for (const auto operation : operations)
            visit(operation);
    return order;
}

struct Port {
    OperationId operation;
    Gate gate;
    int64_t order;
};

struct StateInfo {
    OperationId declaration;
    LogicalType type;
    std::vector<Port> ports;
    bool peeled = false;
};

enum class EdgeKind : uint8_t { Data, State, Effect };

struct Dependency {
    NodeId to;
    StateId state;
    EdgeKind kind;
};

using Dependencies = std::vector<std::vector<Dependency>>;

template <typename T>
void sortUnique(std::vector<T>& entries)
{
    std::ranges::sort(entries);
    entries.erase(std::unique(entries.begin(), entries.end()), entries.end());
}

class Owners {
public:
    explicit Owners(const Graph& graph, const std::vector<Node>& nodes)
    {
        const auto operations = graph.operations();
        const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
        entries_.resize(static_cast<std::size_t>(maxIndex) + 1, noNode);
        for (NodeId node = 0; node < nodes.size(); ++node) {
            for (const auto member : nodes[node].members) {
                auto& entry = entries_.at(member.index);
                if (entry != noNode)
                    throw std::invalid_argument("compute node " + std::to_string(node) +
                        " repeats " + graph.operationDisplayName(member));
                entry = node;
            }
        }
    }

    NodeId find(OperationId operation) const
    {
        return operation.index < entries_.size() ? entries_[operation.index] : noNode;
    }

    NodeId at(OperationId operation) const
    {
        const auto node = entries_.at(operation.index);
        if (node == noNode)
            throw std::invalid_argument("operation has no Compute owner");
        return node;
    }

    void set(OperationId operation, NodeId node)
    {
        if (operation.index >= entries_.size())
            entries_.resize(static_cast<std::size_t>(operation.index) + 1, noNode);
        entries_[operation.index] = node;
    }

private:
    std::vector<NodeId> entries_;
};

std::size_t firstDataOperand(const Graph& graph, OperationId writer)
{
    return graph.opKind(writer) == sim::op::latchWritePort ? 0 : 1;
}

std::vector<NodeId> peelWriters(Graph& graph, Schedule& schedule, Owners& owners,
                                const std::vector<OperationId>& writers, Publications& publications)
{
    if (writers.empty())
        return {};
    const Operations removed(writers.begin(), writers.end());
    Operations moved;
    std::vector<OperationId> todo;
    const auto follow = [&](ValueId value) {
        const auto producer = graph.valueDef(value);
        if (!producer)
            return false;
        const auto owner = owners.find(producer);
        if (owner == noNode)
            return false;
        if (schedule.nodes[owner].kind == NodeKind::Combinational)
            return true;
        const auto effect = operationEffect(graph, producer);
        if (effect != OpEffect::Pure && effect != OpEffect::ReadState)
            return false;
        if (moved.insert(producer).second)
            todo.push_back(producer);
        return true;
    };
    struct PublicationUse {
        OperationId writer;
        std::size_t operand;
        ValueId value;
    };
    std::vector<PublicationUse> toPublish;
    for (const auto writer : writers) {
        const auto operands = graph.opOperands(writer);
        for (std::size_t i = firstDataOperand(graph, writer); i < operands.size(); ++i)
            if (!follow(operands[i]))
                toPublish.push_back({writer, i, operands[i]});
    }
    for (std::size_t i = 0; i < todo.size(); ++i)
        for (const auto value : graph.opOperands(todo[i]))
            follow(value);

    std::vector<NodeId> touched;
    for (const auto writer : writers)
        touched.push_back(owners.at(writer));
    for (const auto operation : todo)
        touched.push_back(owners.at(operation));
    sortUnique(touched);
    const auto originalTouched = touched.size();
    for (std::size_t i = 0; i < originalTouched; ++i) {
        const auto id = touched[i];
        Node published;
        auto& node = schedule.nodes[id];
        auto& members = node.members;
        members.erase(std::remove_if(members.begin(), members.end(), [&](OperationId member) {
            if (moved.contains(member)) {
                published.members.push_back(member);
                return true;
            }
            return removed.contains(member);
        }), members.end());
        if (std::ranges::none_of(members, [&](auto op) { return isWrite(graph.opKind(op)); })) {
            if (std::ranges::any_of(members, [&](auto op) { return isCall(graph.opKind(op)); })) {
                node.kind = NodeKind::Call;
            } else {
                node.kind = NodeKind::Combinational;
                node.gate.clear();
            }
        }
        if (!published.members.empty()) {
            const auto publishedId = schedule.nodes.size();
            for (const auto member : published.members)
                owners.set(member, publishedId);
            touched.push_back(publishedId);
            schedule.nodes.push_back(std::move(published));
        }
    }
    for (const auto writer : writers)
        owners.set(writer, noNode);
    for (const auto operation : todo) {
        for (const auto result : graph.opResults(operation)) {
            for (const auto use : graph.valueUsers(result)) {
                if (const auto found = owners.find(use.operation); found != noNode)
                    touched.push_back(found);
            }
        }
    }
    // Publish NBA operands that have no combinational producer.
    for (const auto& use : toPublish) {
        auto& value = publications[use.value];
        if (!value) {
            const auto operation = graph.createTemporaryOperation(grh::op::assign);
            value = graph.createTemporaryValue(graph.valueLogicalType(use.value));
            graph.addOperand(operation, use.value);
            graph.addResult(operation, value);
            schedule.cones.operations.emplace(operation, Cone::Compute);
            schedule.units.push_back(operation);
            owners.set(operation, schedule.nodes.size());
            touched.push_back(schedule.nodes.size());
            schedule.nodes.push_back({NodeKind::Combinational, {}, {operation}});
        }
        graph.replaceOperand(use.writer, use.operand, value);
    }
    sortUnique(touched);
    return touched;
}

struct StateReaders {
    std::vector<StateId> states;
    std::vector<NodeId> producers;
};

StateReaders collectNodeInputs(
    const Graph& graph, const Node& node, NodeId id, const Owners& owners,
    const std::unordered_map<OperationId, StateId, OperationIdHash>& readerStates)
{
    StateReaders input;
    for (const auto member : node.members) {
        if (const auto read = readerStates.find(member); read != readerStates.end())
            input.states.push_back(read->second);
        for (const auto operand : computeOperands(graph, member)) {
            const auto producer = owners.find(graph.valueDef(operand));
            if (producer != noNode && producer != id)
                input.producers.push_back(producer);
        }
    }
    sortUnique(input.states);
    sortUnique(input.producers);
    return input;
}

class DependencyGraph {
public:
    DependencyGraph(const Graph& graph, const Schedule& schedule, const Owners& owners,
                    const std::vector<StateInfo>& states, const std::vector<OperationId>& effects,
                    const std::unordered_map<OperationId, StateId, OperationIdHash>& readerStates,
                    std::size_t threads)
        : inputs_(schedule.nodes.size()), outgoing_(schedule.nodes.size()),
          access_(states.size()), stateSources_(states.size())
    {
        simplify::parallelFor(inputs_.size(), threads, [&](NodeId node) {
            inputs_[node] = collectNodeInputs(graph, schedule.nodes[node], node, owners, readerStates);
        });
        for (NodeId node = 0; node < inputs_.size(); ++node) {
            for (const auto source : inputs_[node].producers)
                outgoing_[source].push_back({node, noState, EdgeKind::Data});
            for (const auto state : inputs_[node].states)
                access_[state].readers.push_back(node);
        }
        for (StateId state = 0; state < states.size(); ++state) {
            access_[state].declaration = states[state].declaration;
            updateWriters(state, states[state], owners);
        }
        // Peeling moves pure calculations and state reads. External effects
        // retain their owners, so this chain can be built once.
        NodeId previous = noNode;
        for (const auto effect : effects) {
            const auto found = owners.find(effect);
            if (found == noNode)
                continue;
            if (previous != noNode && previous != found)
                outgoing_[previous].push_back({found, noState, EdgeKind::Effect});
            previous = found;
        }
    }

    void update(const Graph& graph, const Schedule& schedule, const Owners& owners,
                StateId peeled, const std::vector<StateInfo>& states,
                const std::unordered_map<OperationId, StateId, OperationIdHash>& readerStates,
                const std::vector<NodeId>& touched)
    {
        inputs_.resize(schedule.nodes.size());
        outgoing_.resize(schedule.nodes.size());
        std::vector<StateId> affectedStates{peeled};
        for (const auto node : touched) {
            auto& input = inputs_[node];
            for (const auto producer : input.producers) {
                std::erase_if(outgoing_[producer], [&](const Dependency& edge) {
                    return edge.kind == EdgeKind::Data && edge.to == node;
                });
            }
            auto next = collectNodeInputs(graph, schedule.nodes[node], node, owners, readerStates);
            if (input.states != next.states) {
                for (const auto state : input.states) {
                    auto& readers = access_[state].readers;
                    const auto entry = std::ranges::lower_bound(readers, node);
                    readers.erase(entry);
                    affectedStates.push_back(state);
                }
                for (const auto state : next.states) {
                    auto& readers = access_[state].readers;
                    readers.insert(std::ranges::lower_bound(readers, node), node);
                    affectedStates.push_back(state);
                }
            }
            for (const auto producer : next.producers)
                outgoing_[producer].push_back({node, noState, EdgeKind::Data});
            input = std::move(next);
        }
        sortUnique(affectedStates);
        for (const auto state : affectedStates)
            updateWriters(state, states[state], owners);
    }

    const Dependencies& outgoing() const { return outgoing_; }
    std::vector<State> takeAccess() { return std::move(access_); }

private:
    void updateWriters(StateId state, const StateInfo& info, const Owners& owners)
    {
        auto& metadata = access_[state];
        // The writer chain makes every reader -> first writer edge sufficient.
        // If the reader is the first writer, its intra-node reads already come first.
        // Retain the old sources until their tagged edges have been removed.
        for (const auto source : stateSources_[state]) {
            std::erase_if(outgoing_[source], [&](const Dependency& edge) {
                return edge.state == state;
            });
        }
        auto& sources = stateSources_[state];
        sources.clear();
        metadata.writers.clear();
        if (info.peeled) {
            if (metadata.nba.empty())
                for (const auto& port : info.ports)
                    metadata.nba.push_back(port.operation);
            return;
        }

        NodeId first = noNode;
        NodeId previous = noNode;
        for (const auto& port : info.ports) {
            const auto writer = owners.at(port.operation);
            if (first == noNode)
                first = writer;
            if (previous != noNode && previous != writer) {
                outgoing_[previous].push_back({writer, state, EdgeKind::State});
                sources.push_back(previous);
            }
            metadata.writers.push_back(writer);
            previous = writer;
        }
        sortUnique(metadata.writers);
        if (first == noNode)
            return;
        for (const auto reader : metadata.readers) {
            if (reader != first) {
                outgoing_[reader].push_back({first, state, EdgeKind::State});
                sources.push_back(reader);
            }
        }
        sortUnique(sources);
    }

    std::vector<StateReaders> inputs_;
    Dependencies outgoing_;
    std::vector<State> access_;
    std::vector<std::vector<NodeId>> stateSources_;
};

std::vector<NodeId> computeOrder(const std::vector<Node>& nodes, const Dependencies& dependencies)
{
    std::vector<std::size_t> indegree(nodes.size());
    for (const auto& source : dependencies)
        for (const auto edge : source)
            ++indegree[edge.to];

    std::priority_queue<NodeId, std::vector<NodeId>, std::greater<>> writes;
    std::priority_queue<NodeId, std::vector<NodeId>, std::greater<>> other;
    const auto enqueue = [&](NodeId node) {
        (nodes[node].kind == NodeKind::Write ? writes : other).push(node);
    };
    for (NodeId node = 0; node < nodes.size(); ++node)
        if (!nodes[node].members.empty() && !indegree[node])
            enqueue(node);

    std::vector<NodeId> order;
    order.reserve(nodes.size());
    while (!writes.empty() || !other.empty()) {
        auto& ready = writes.empty() ? other : writes;
        const auto node = ready.top();
        ready.pop();
        order.push_back(node);
        for (const auto edge : dependencies[node])
            if (--indegree[edge.to] == 0)
                enqueue(edge.to);
    }
    return order;
}

// Start from a valid topological order. A write bundle can wait for more
// writers in its group until the next node that depends on it. Intra-group
// state edges need not flush the group: the original writer order applies.
WriteGrouping groupWrites(const Graph& graph, Schedule& schedule, Owners& owners,
                          const Dependencies& dependencies)
{
    const auto capacity = schedule.unboundedWrites ? std::numeric_limits<std::size_t>::max()
                                                   : schedule.capacityLimit();
    struct Group {
        NodeId pending = noNode;
        std::size_t lastUse = noNode;
        std::size_t nodesRemaining = 0;
    };
    std::unordered_map<int64_t, Group> groups;
    std::vector<Group*> groupOf(schedule.nodes.size());
    for (const auto id : schedule.compute) {
        const auto& node = schedule.nodes[id];
        if (node.kind != NodeKind::Write)
            continue;
        std::optional<int64_t> group;
        bool eligible = true;
        for (const auto operation : node.members) {
            const auto memberGroup = readAttribute<int64_t>(graph, operation, simplify::writeGroupAttr);
            if (!isWrite(graph.opKind(operation)) || !memberGroup || (group && *group != *memberGroup)) {
                eligible = false;
                break;
            }
            group = memberGroup;
        }
        if (eligible && group) {
            auto& entry = groups[*group];
            ++entry.nodesRemaining;
            groupOf[id] = &entry;
        }
    }
    WriteGrouping stats;
    if (groups.empty())
        return stats;

    std::vector<std::size_t> positions(schedule.nodes.size());
    for (std::size_t i = 0; i < schedule.compute.size(); ++i)
        positions[schedule.compute[i]] = i;
    std::vector<NodeId> ordered;
    ordered.reserve(schedule.compute.size());
    const auto terminal = [&](OperationId operation) {
        if (graph.opKind(operation) != sim::op::systemTask)
            return false;
        const auto attr = readAttribute<std::string>(graph, operation, "name").value_or("");
        auto name = std::string_view(attr);
        if (name.starts_with('$'))
            name.remove_prefix(1);
        return name == "finish" || name == "stop" || name == "fatal";
    };
    // Emitted terminal tasks can expose the committed state by exiting
    // immediately. Keep writes on the same side of those calls.
    auto nextTerminal = noNode;
    std::vector<std::size_t> terminals(schedule.compute.size(), noNode);
    for (std::size_t i = schedule.compute.size(); i-- > 0;) {
        terminals[i] = nextTerminal;
        const auto& node = schedule.nodes[schedule.compute[i]];
        if (node.kind == NodeKind::Call && std::ranges::any_of(node.members, terminal))
            nextTerminal = i;
    }
    const auto flush = [&](Group& group) {
        ordered.push_back(group.pending);
        group.pending = noNode;
        group.lastUse = noNode;
    };

    // Assign the first outside dependency of each pending group as its
    // deadline. Several groups may have the same deadline. Each gets its own
    // row on that node, and stale rows are ignored after an earlier flush.
    struct Deadline {
        Group* group;
        NodeId pending;
        bool terminal;
    };
    std::vector<std::vector<Deadline>> deadlines(schedule.compute.size());
    for (std::size_t i = 0; i < schedule.compute.size(); ++i) {
        for (const auto& [earlier, pending, terminal] : deadlines[i]) {
            if (earlier->pending != pending || earlier->lastUse != i)
                continue;
            if (terminal)
                stats.terminalSplits += earlier->nodesRemaining != 0;
            else
                stats.dependencySplits += earlier->nodesRemaining != 0;
            flush(*earlier);
        }
        const auto id = schedule.compute[i];
        auto* group = groupOf[id];
        if (!group) {
            ordered.push_back(id);
            continue;
        }
        --group->nodesRemaining;
        auto& node = schedule.nodes[id];
        if (group->pending != noNode) {
            auto& pending = schedule.nodes[group->pending];
            if (pending.gate != node.gate || pending.members.size() > capacity ||
                node.members.size() > capacity - pending.members.size()) {
                ++stats.capacitySplits;
                flush(*group);
            }
        }
        if (group->pending == noNode) {
            group->pending = id;
        } else {
            auto& pending = schedule.nodes[group->pending];
            for (const auto operation : node.members) {
                pending.members.push_back(operation);
                owners.set(operation, group->pending);
            }
            node.members.clear();
            ++stats.mergedNodes;
        }
        if (group->nodesRemaining == 0 || schedule.nodes[group->pending].members.size() >= capacity) {
            stats.capacitySplits += group->nodesRemaining != 0;
            flush(*group);
            continue;
        }
        auto deadline = std::min(group->lastUse, terminals[i]);
        for (const auto& edge : dependencies[id]) {
            if (edge.kind == EdgeKind::State && groupOf[edge.to] == group)
                continue;
            deadline = std::min(deadline, positions[edge.to]);
        }
        if (deadline != group->lastUse) {
            group->lastUse = deadline;
            deadlines[deadline].push_back({group, group->pending, deadline == terminals[i]});
        }
    }
    schedule.compute = std::move(ordered);
    return stats;
}

std::vector<NodeId> stronglyConnected(const Dependencies& dependencies)
{
    const auto size = dependencies.size();
    struct Frame {
        NodeId node;
        std::size_t nextEdge = 0;
    };
    std::vector<NodeId> discovery(size, noNode);
    std::vector<NodeId> low(size);
    std::vector<NodeId> component(size, noNode);
    std::vector<NodeId> pending;
    std::vector<Frame> stack;
    NodeId visit = 0;
    const auto enter = [&](NodeId node) {
        low[node] = discovery[node] = visit++;
        pending.push_back(node);
        stack.push_back({node});
    };
    for (NodeId root = 0; root < size; ++root) {
        if (discovery[root] != noNode)
            continue;
        enter(root);
        while (!stack.empty()) {
            auto& frame = stack.back();
            const auto node = frame.node;
            if (frame.nextEdge < dependencies[node].size()) {
                const auto successor = dependencies[node][frame.nextEdge++].to;
                if (discovery[successor] == noNode)
                    enter(successor);
                else if (component[successor] == noNode)
                    low[node] = std::min(low[node], discovery[successor]);
                continue;
            }
            stack.pop_back();
            if (!stack.empty())
                low[stack.back().node] = std::min(low[stack.back().node], low[node]);
            if (low[node] == discovery[node]) {
                NodeId member;
                do {
                    member = pending.back();
                    pending.pop_back();
                    component[member] = node;
                } while (member != node);
            }
        }
    }
    return component;
}

StateId chooseState(const Graph& graph, const Schedule& schedule,
                    const std::vector<StateInfo>& states, const Dependencies& dependencies,
                    std::size_t threads)
{
    const auto scc = stronglyConnected(dependencies);
    std::vector<StateId> candidates(dependencies.size(), noState);
    const auto priority = [&](StateId state) {
        const auto& type = states[state].type;
        return std::tuple{!type.shape.empty(), type.width, state};
    };
    simplify::parallelFor(dependencies.size(), threads, [&](NodeId source) {
        for (const auto edge : dependencies[source]) {
            if (scc[source] != scc[edge.to] || edge.state == noState)
                continue;
            auto& best = candidates[source];
            if (best == noState || priority(edge.state) < priority(best))
                best = edge.state;
        }
    });
    StateId best = noState;
    for (const auto state : candidates)
        if (state != noState && (best == noState || priority(state) < priority(best)))
            best = state;
    if (best != noState)
        return best;

    for (NodeId source = 0; source < dependencies.size(); ++source) {
        for (const auto edge : dependencies[source]) {
            if (scc[source] == scc[edge.to])
                throw std::invalid_argument("data or effect dependency cycle from node " +
                    std::to_string(source) + " (" +
                    graph.operationDisplayName(schedule.nodes[source].members.front()) +
                    ") to node " + std::to_string(edge.to) + " (" +
                    graph.operationDisplayName(schedule.nodes[edge.to].members.front()) + ")");
        }
    }
    return noState;
}

enum class OrderStep {
    PrepareStateAccess,
    PeelInterleavedWriters,
    BuildDependencies,
    PeelCyclicWriters,
    ComputeTopologicalOrder,
    GroupAnnotatedWrites,
    LegalizeAndOrder,
};

constexpr AgendaStep<OrderStep> orderAgenda[] = {
    {OrderStep::PrepareStateAccess, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderStep::PeelInterleavedWriters, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderStep::BuildDependencies, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderStep::PeelCyclicWriters, {}, CandidateSelection::Best, AgendaStop::NoApplicableCandidate},
    {OrderStep::ComputeTopologicalOrder, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderStep::GroupAnnotatedWrites, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderStep::LegalizeAndOrder, {}, CandidateSelection::All, AgendaStop::AfterScan},
};

constexpr std::string_view orderPhaseNames[] = {
    "PrepareStateAccess", "PeelInterleavedWriters", "BuildDependencies", "PeelCyclicWriters",
    "ComputeTopologicalOrder", "GroupAnnotatedWrites", "LegalizeAndOrder",
};

enum class OrderedGraphStep {
    AnalyzeOrderedGraph,
    SinkPrivateComputations,
    DelayCompatibleWrites,
    ContractAdjacentWrites,
    RefreshOrderedGraph,
};

constexpr std::string_view sinkPrivateAction = "sinkPrivateCalculation";
constexpr std::string_view mergeWritesAction = "mergeAdjacentWrites";
constexpr std::string_view sinkPrivateActions[] = {sinkPrivateAction};
constexpr std::string_view mergeWritesActions[] = {mergeWritesAction};

constexpr AgendaStep<OrderedGraphStep> orderedGraphAgenda[] = {
    {OrderedGraphStep::AnalyzeOrderedGraph, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderedGraphStep::SinkPrivateComputations, sinkPrivateActions, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderedGraphStep::DelayCompatibleWrites, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderedGraphStep::ContractAdjacentWrites, mergeWritesActions, CandidateSelection::All, AgendaStop::AfterScan},
    {OrderedGraphStep::RefreshOrderedGraph, {}, CandidateSelection::All, AgendaStop::AfterScan},
};

constexpr std::string_view orderedGraphPhaseNames[] = {
    "AnalyzeOrderedGraph", "SinkPrivateComputations", "DelayCompatibleWrites",
    "ContractAdjacentWrites", "RefreshOrderedGraph",
};

} // namespace

std::vector<OperationId> orderedEffects(const Graph& graph)
{
    return operationOrder(graph, false).effects;
}

std::vector<OperationId> effectTopologicalOperations(const Graph& graph)
{
    return operationOrder(graph).all;
}

WriteGrouping orderGraph(Graph& graph, Schedule& schedule, std::size_t threads, const guide::Model&)
{
    std::vector<StateInfo> states;
    std::unordered_map<OperationId, StateId, OperationIdHash> stateIds;
    const auto operations = graph.operations();
    for (const auto operation : operations) {
        const auto kind = graph.opKind(operation);
        if (kind == grh::op::registerDecl || kind == grh::op::latch) {
            stateIds.emplace(operation, states.size());
            states.push_back({operation, grh::stateLogicalType(graph, operation), {}});
        }
    }

    std::unordered_map<OperationId, StateId, OperationIdHash> readerStates;
    std::unordered_map<OperationId, int64_t, OperationIdHash> writerOrders;
    for (const auto operation : operations) {
        const auto kind = graph.opKind(operation);
        if (isWrite(kind)) {
            const auto state = stateIds.at(stateDeclaration(graph, operation));
            const auto order = readAttribute<int64_t>(graph, operation, "writerOrder").value();
            states[state].ports.push_back({operation, eventGate(graph, operation), order});
            writerOrders.emplace(operation, order);
        } else if (isRead(kind)) {
            readerStates.emplace(operation, stateIds.at(stateDeclaration(graph, operation)));
        }
    }
    Owners owners(graph, schedule.nodes);
    const auto prepareStateAccess = [&] {
        simplify::parallelFor(states.size(), threads, [&](StateId state) {
            auto& info = states[state];
            auto& ports = info.ports;
            std::ranges::sort(ports, {}, &Port::order);
            std::set<Gate, decltype([](const Gate& left, const Gate& right) {
                return std::lexicographical_compare(left.begin(), left.end(), right.begin(), right.end(),
                    [](OperationId a, OperationId b) { return a.index < b.index; });
            })> seen;
            const Gate* previous = nullptr;
            for (const auto& port : ports) {
                if ((!previous || *previous != port.gate) && !seen.insert(port.gate).second)
                    info.peeled = true;
                previous = &port.gate;
            }
        });
    };

    Publications publications;
    const auto peelInterleavedWriters = [&] {
        std::vector<OperationId> interleaved;
        for (const auto& state : states)
            if (state.peeled)
                for (const auto& port : state.ports)
                    interleaved.push_back(port.operation);
        peelWriters(graph, schedule, owners, interleaved, publications);
    };

    OperationOrder operationsByOrder;
    std::optional<DependencyGraph> dependencies;
    const auto buildDependencies = [&] {
        operationsByOrder = operationOrder(graph);
        dependencies.emplace(graph, schedule, owners, states, operationsByOrder.effects,
                             readerStates, threads);
    };

    const auto peelCyclicWriters = [&] {
        while (true) {
            const auto state = chooseState(graph, schedule, states, dependencies->outgoing(), threads);
            if (state == noState)
                break;
            states[state].peeled = true;
            std::vector<OperationId> writers;
            for (const auto& port : states[state].ports)
                writers.push_back(port.operation);
            const auto touched = peelWriters(graph, schedule, owners, writers, publications);
            dependencies->update(graph, schedule, owners, state, states, readerStates, touched);
        }
    };

    const auto computeTopologicalOrder = [&] {
        schedule.compute = computeOrder(schedule.nodes, dependencies->outgoing());
        schedule.states = dependencies->takeAccess();
    };

    WriteGrouping grouping;
    const auto groupAnnotatedWrites = [&] {
        grouping = groupWrites(graph, schedule, owners, dependencies->outgoing());
        if (grouping.mergedNodes) {
            // Before private sinking, the merged nodes contain only write ports.
            // Use the original ports to rebuild their ownership.
            for (StateId id = 0; id < schedule.states.size(); ++id) {
                auto& access = schedule.states[id];
                if (states[id].peeled)
                    continue;
                access.writers.clear();
                for (const auto& port : states[id].ports)
                    access.writers.push_back(owners.at(port.operation));
                sortUnique(access.writers);
            }
        }
    };

    const auto legalizeAndOrder = [&] {
        for (auto& copy : schedule.copies)
            copy.destination = owners.at(copy.copy);

        // Stable IDs keep updates local. Compact the empty nodes only after ordering.
        std::vector<NodeId> remap(schedule.nodes.size(), noNode);
        NodeId next = 0;
        for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
            if (!schedule.nodes[node].members.empty()) {
                remap[node] = next++;
                if (remap[node] != node)
                    schedule.nodes[remap[node]] = std::move(schedule.nodes[node]);
            }
        }
        if (schedule.compute.size() != next)
            throw std::logic_error("incomplete Compute order without a dependency cycle");
        schedule.nodes.resize(next);
        for (auto& node : schedule.compute)
            node = remap[node];
        for (auto& state : schedule.states) {
            for (auto& node : state.readers)
                node = remap[node];
            for (auto& node : state.writers)
                node = remap[node];
        }
        for (auto& copy : schedule.copies)
            copy.destination = remap[copy.destination];

        const auto orderedOperations = graph.operations();
        const auto maxIndex = orderedOperations.empty() ? 0 :
            std::ranges::max(orderedOperations, {}, &OperationId::index).index;
        std::vector<std::size_t> positions(static_cast<std::size_t>(maxIndex) + 1, noNode);
        for (std::size_t i = 0; i < operationsByOrder.all.size(); ++i)
            positions[operationsByOrder.all[i].index] = i;
        auto nextPosition = operationsByOrder.all.size();
        for (const auto operation : orderedOperations)
            if (positions[operation.index] == noNode)
                positions[operation.index] = nextPosition++;
        simplify::parallelFor(schedule.nodes.size(), threads, [&](NodeId node) {
            auto& members = schedule.nodes[node].members;
            const auto key = [&](OperationId operation) {
                const auto order = std::as_const(writerOrders).find(operation);
                const auto position = positions[operation.index];
                if (order == writerOrders.end())
                    return std::tuple{false, int64_t{0}, position};
                return std::tuple{true, order->second, position};
            };
            std::ranges::sort(members, [&](OperationId left, OperationId right) {
                return key(left) < key(right);
            });
        });
        buildBoundaries(graph, schedule, threads);
    };

    using Step = AgendaStep<OrderStep>;
    StructurePhases phases(graph);
    runAgenda(std::span<const Step>{orderAgenda}, [&](const Step& step) {
        switch (step.work) {
        case OrderStep::PrepareStateAccess: prepareStateAccess(); break;
        case OrderStep::PeelInterleavedWriters: peelInterleavedWriters(); break;
        case OrderStep::BuildDependencies: buildDependencies(); break;
        case OrderStep::PeelCyclicWriters: peelCyclicWriters(); break;
        case OrderStep::ComputeTopologicalOrder: computeTopologicalOrder(); break;
        case OrderStep::GroupAnnotatedWrites: groupAnnotatedWrites(); break;
        case OrderStep::LegalizeAndOrder: legalizeAndOrder(); break;
        }
        phases.record(orderPhaseNames[static_cast<std::size_t>(step.work)], schedule);
    });
    return grouping;
}

PartitionImprovement optimizeOrderedGraph(const Graph& graph, Schedule& schedule,
                                          std::size_t threads, const guide::Model& model)
{
    const auto capacity = schedule.unboundedWrites ? std::numeric_limits<std::size_t>::max()
                                                   : schedule.capacityLimit();
    const auto edgeCount = [&] {
        std::size_t edges = 0;
        for (const auto& boundary : schedule.boundaries)
            if (boundary.producer != noNode)
                edges += boundary.consumers.size();
        return edges;
    };
    PartitionImprovement stats;
    stats.initialNodes = schedule.nodes.size();
    stats.initialEdges = edgeCount();
    Owners owners(graph, schedule.nodes);
    const ActionContext context{schedule, model};
    using Step = AgendaStep<OrderedGraphStep>;
    std::vector<std::size_t> position(schedule.nodes.size());
    std::unordered_map<OperationId, std::size_t, OperationIdHash> firstWriter;
    struct Candidate {
        OperationId user;
        bool multiple = false;
    };
    struct NodeAnalysis {
        std::size_t weight = 0;
        bool pure = true;
        bool annotatedWrite = false;
        std::vector<Candidate> candidates;
    };
    std::vector<NodeAnalysis> analysis(schedule.nodes.size());

    const auto analyzeOrderedGraph = [&] {
        for (std::size_t i = 0; i < schedule.compute.size(); ++i)
            position[schedule.compute[i]] = i;

        // A state read may be delayed only to a site which still precedes every
        // in-place writer, including a read in the destination writer itself.
        firstWriter.reserve(schedule.states.size());
        for (const auto& state : schedule.states) {
            auto first = noNode;
            for (const auto writer : state.writers)
                first = std::min(first, position[writer]);
            firstWriter.emplace(state.declaration, first);
        }
        const std::unordered_set<ValueId, ValueIdHash> visible(
            schedule.cones.visible.begin(), schedule.cones.visible.end());
        simplify::parallelFor(schedule.nodes.size(), threads, [&](NodeId node) {
            const auto& source = schedule.nodes[node];
            auto& row = analysis[node];
            if (source.decodeFamily) {
                row.weight = 1;
                return;
            }
            row.weight = source.members.size();
            if (source.kind == NodeKind::Combinational)
                row.candidates.resize(source.members.size());
            for (std::size_t i = 0; i < source.members.size(); ++i) {
                const auto operation = source.members[i];
                const auto effect = operationEffect(graph, operation);
                const auto kind = graph.opKind(operation);
                const bool pure = effect == OpEffect::Pure || isRead(kind);
                const bool writer = isWrite(kind);
                row.pure &= pure || writer;
                if (writer)
                    row.annotatedWrite |= readAttribute<int64_t>(graph, operation, simplify::writeGroupAttr).has_value();
                if (graph.opKind(operation) == simplify::fixedPoint) {
                    const auto name = readAttribute<std::string>(graph, operation, "bodyGraph").value();
                    const auto* body = graph.owner().findGraph(name);
                    if (!body)
                        throw std::invalid_argument("Missing fixed-point body " + name);
                    row.weight += std::max<std::size_t>(1, body->operations().size()) - 1;
                    // The fixed-point unit is already indivisible.
                    continue;
                }
                if (source.kind != NodeKind::Combinational || !pure)
                    continue;
                Candidate candidate;
                bool escapes = false;
                for (const auto result : graph.opResults(operation)) {
                    if (visible.contains(result)) {
                        escapes = true;
                        break;
                    }
                    for (const auto& use : graph.valueUsers(result)) {
                        if (owners.find(use.operation) == noNode) {
                            escapes = true;
                            break;
                        }
                        if (!candidate.user)
                            candidate.user = use.operation;
                        else if (candidate.user != use.operation)
                            candidate.multiple = true;
                    }
                    if (escapes)
                        break;
                }
                if (!escapes)
                    row.candidates[i] = candidate;
            }
        });
    };

    const auto sinkPrivateComputations = [&](const Step& step) {
        // Sink private computations into a later write node in reverse dependency
        // order. All outside consumers and the phase-visible values are excluded.
        // The sequential commit makes ownership and capacity decisions deterministic.
        struct PrivateMove {
            NodeId source;
            NodeId destination;
            OperationId operation;
            bool multiple;
        };
        std::vector<std::vector<OperationId>> moved(schedule.nodes.size());
        const Action sinkPrivateCalculation{
            sinkPrivateAction,
            [&](const ActionContext& context, const PrivateMove& candidate) {
                const auto [source, destination, operation, multiple] = candidate;
                if (destination == noNode || context.partition.nodes[destination].kind != NodeKind::Write ||
                    !analysis[destination].pure || analysis[destination].weight >= capacity ||
                    position[destination] <= position[source])
                    return false;
                if (multiple) {
                    for (const auto result : graph.opResults(operation))
                        for (const auto& use : graph.valueUsers(result))
                            if (owners.find(use.operation) != destination)
                                return false;
                }
                return !isRead(graph.opKind(operation)) ||
                    position[destination] <= firstWriter.at(stateDeclaration(graph, operation));
            },
            alwaysWorthwhile,
            [&](const PrivateMove& candidate) {
                const auto source = candidate.source;
                const auto destination = candidate.destination;
                const auto operation = candidate.operation;
                owners.set(operation, destination);
                moved[destination].push_back(operation);
                ++analysis[destination].weight;
                --analysis[source].weight;
                ++stats.privateMembers;
            },
        };
        runCandidates<PrivateMove>(step, context, sinkPrivateCalculation, [&](auto consider) {
            for (auto it = schedule.compute.rbegin(); it != schedule.compute.rend(); ++it) {
                const auto source = *it;
                const auto& members = schedule.nodes[source].members;
                const auto& row = analysis[source];
                for (std::size_t i = row.candidates.size(); i > 0; --i) {
                    const auto candidate = row.candidates[i - 1];
                    if (candidate.user) {
                        const auto destination = owners.find(candidate.user);
                        consider({source, destination, members[i - 1], candidate.multiple});
                    }
                }
            }
        });
        simplify::parallelFor(schedule.nodes.size(), threads, [&](NodeId node) {
            auto& members = schedule.nodes[node].members;
            if (schedule.nodes[node].kind == NodeKind::Combinational) {
                std::erase_if(members, [&](OperationId operation) { return owners.find(operation) != node; });
            } else if (!moved[node].empty()) {
                // These upstream operations cannot depend on an original private
                // value in the write node because it has no outgoing data edges.
                members.insert(members.begin(), moved[node].rbegin(), moved[node].rend());
            }
        });
        stats.privateNodes = std::ranges::count_if(schedule.nodes, [](const auto& node) {
            return !node.members.empty();
        });
        if (stats.privateMembers)
            buildBoundaries(graph, schedule, threads);
        stats.privateEdges = edgeCount();
    };

    std::vector<NodeId> reordered;
    const auto delayCompatibleWrites = [&] {
        // Writes can be delayed across pure combinational nodes: they publish no
        // data and the existing order forbids a later Compute read of any state
        // they write. A different gate, external effect or capacity limit ends
        // the candidate group. Delaying across a bounded gap keeps nearby writes
        // eligible even when the ready-write policy interleaved their suppliers.
        reordered.reserve(stats.privateNodes);
        std::vector<NodeId> pendingWrites;
        std::vector<NodeId> gap;
        std::size_t pendingWeight = 0;
        std::size_t crossed = 0;
        const auto flush = [&] {
            reordered.insert(reordered.end(), pendingWrites.begin(), pendingWrites.end());
            reordered.insert(reordered.end(), gap.begin(), gap.end());
            pendingWrites.clear();
            gap.clear();
            pendingWeight = 0;
            crossed = 0;
        };
        constexpr std::size_t maxCrossedCombinational = 8;
        for (const auto node : schedule.compute) {
            const auto& source = schedule.nodes[node];
            const auto& row = analysis[node];
            if (source.members.empty())
                continue;
            if (source.kind == NodeKind::Write && row.pure && !row.annotatedWrite) {
                if (!pendingWrites.empty() &&
                    (schedule.nodes[pendingWrites.front()].gate != source.gate ||
                     pendingWeight > capacity || row.weight > capacity - pendingWeight)) {
                    flush();
                }
                if (!gap.empty()) {
                    reordered.insert(reordered.end(), gap.begin(), gap.end());
                    crossed += gap.size();
                    stats.crossedCombinational += gap.size();
                    gap.clear();
                }
                pendingWrites.push_back(node);
                pendingWeight += row.weight;
            } else if (source.kind == NodeKind::Combinational && row.pure && !pendingWrites.empty() &&
                       crossed + gap.size() < maxCrossedCombinational) {
                gap.push_back(node);
            } else {
                flush();
                reordered.push_back(node);
            }
        }
        flush();
    };

    std::vector<Node> compacted;
    std::vector<NodeId> remap;
    const auto contractAdjacentWrites = [&](const Step& step) {
        // Contract consecutive nodes in the resulting valid topological order.
        // Consecutive writes have no outgoing data values, and moving all reads
        // before all writes preserves the round-entry state semantics.
        compacted.reserve(stats.privateNodes);
        remap.assign(schedule.nodes.size(), noNode);
        std::size_t weight = 0;
        bool compatible = false;
        const Action mergeAdjacentWrites{
            mergeWritesAction,
            [&](const ActionContext& context, NodeId candidate) {
                const auto& source = context.partition.nodes[candidate];
                const auto& row = analysis[candidate];
                return compatible && row.pure && !row.annotatedWrite && source.kind == NodeKind::Write &&
                    compacted.back().kind == source.kind && compacted.back().gate == source.gate &&
                    weight <= capacity && row.weight <= capacity - weight;
            },
            alwaysWorthwhile,
            [&](NodeId candidate) {
                const auto& source = schedule.nodes[candidate];
                auto& destination = compacted.back().members;
                destination.insert(destination.end(), source.members.begin(), source.members.end());
                weight += analysis[candidate].weight;
                ++stats.mergedWrites;
            },
        };
        const bool mergeEnabled = step.enables(mergeAdjacentWrites.name);
        for (const auto node : reordered) {
            auto& source = schedule.nodes[node];
            const auto& row = analysis[node];
            if (source.members.empty())
                continue;
            if (!mergeEnabled || !tryAction(context, mergeAdjacentWrites, node)) {
                compacted.push_back(std::move(source));
                weight = row.weight;
                compatible = row.pure && !row.annotatedWrite;
            }
            remap[node] = compacted.size() - 1;
        }
    };

    const auto refreshOrderedGraph = [&] {
        for (auto& copy : schedule.copies)
            copy.destination = remap[owners.at(copy.copy)];
        schedule.nodes = std::move(compacted);
        schedule.compute.resize(schedule.nodes.size());
        for (NodeId node = 0; node < schedule.nodes.size(); ++node)
            schedule.compute[node] = node;

        // Rebuild reader lists from actual ownership, as a moved private state
        // read no longer belongs to the old combinational node. Write lists can
        // simply be remapped because the optimization only merges existing writes.
        std::vector<std::vector<OperationId>> nodeReads(schedule.nodes.size());
        simplify::parallelFor(schedule.nodes.size(), threads, [&](NodeId node) {
            auto& members = schedule.nodes[node].members;
            if (schedule.nodes[node].kind == NodeKind::Write) {
                std::stable_partition(members.begin(), members.end(), [&](OperationId operation) {
                    return !isWrite(graph.opKind(operation));
                });
            }
            auto& reads = nodeReads[node];
            for (const auto operation : members)
                if (isRead(graph.opKind(operation)))
                    reads.push_back(stateDeclaration(graph, operation));
            std::ranges::sort(reads, {}, &OperationId::index);
            reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
        });
        std::unordered_map<OperationId, State*, OperationIdHash> stateByDeclaration;
        stateByDeclaration.reserve(schedule.states.size());
        for (auto& state : schedule.states) {
            stateByDeclaration.emplace(state.declaration, &state);
            state.readers.clear();
            for (auto& node : state.writers)
                node = remap[node];
            sortUnique(state.writers);
        }
        for (NodeId node = 0; node < nodeReads.size(); ++node)
            for (const auto declaration : nodeReads[node])
                stateByDeclaration.at(declaration)->readers.push_back(node);
        buildBoundaries(graph, schedule, threads);
        stats.finalNodes = schedule.nodes.size();
        stats.finalEdges = edgeCount();

        // A combinational reader of an in-place state must still sample it at
        // round entry, so every write-to-reader wake edge must point backward.
        std::vector<bool> blockedWrites(schedule.nodes.size());
        for (const auto& state : schedule.states) {
            if (state.writers.empty())
                continue;
            const auto readers = std::ranges::count_if(state.readers, [&](NodeId reader) {
                return schedule.nodes[reader].kind == NodeKind::Combinational;
            });
            if (readers == 0)
                continue;
            stats.readBeforeWriteWakeEdges += readers * state.writers.size();
            for (const auto writer : state.writers)
                blockedWrites[writer] = true;
        }
        stats.readBeforeWriteNodes = std::ranges::count(blockedWrites, true);
    };

    StructurePhases phases(graph);
    runAgenda(std::span<const Step>{orderedGraphAgenda}, [&](const Step& step) {
        switch (step.work) {
        case OrderedGraphStep::AnalyzeOrderedGraph: analyzeOrderedGraph(); break;
        case OrderedGraphStep::SinkPrivateComputations: sinkPrivateComputations(step); break;
        case OrderedGraphStep::DelayCompatibleWrites: delayCompatibleWrites(); break;
        case OrderedGraphStep::ContractAdjacentWrites: contractAdjacentWrites(step); break;
        case OrderedGraphStep::RefreshOrderedGraph: refreshOrderedGraph(); break;
        }
        const auto phase = orderedGraphPhaseNames[static_cast<std::size_t>(step.work)];
        if (step.work == OrderedGraphStep::ContractAdjacentWrites)
            phases.record(phase, compacted);
        else
            phases.record(phase, schedule);
    });
    return stats;
}

} // namespace wolvrix::lib::transform::partition
