#include "transform/grhsim/split-compute-nba.hpp"

#include "dialect/grh/ops.hpp"
#include "event-partition.hpp"

#include <queue>
#include <tuple>

namespace wolvrix::lib::transform::grhsim {
namespace {
using namespace core;
using namespace detail;

std::string scheduleKey(const Graph& graph) {
    return "grhsim.nbaSchedule/" + std::to_string(graph.owner().instanceId()) + "/" +
           std::to_string(graph.id().index) + "/" + std::to_string(graph.id().generation);
}

using Node = std::size_t;
using Edge = std::pair<Node, Node>;

struct Constraint {
    Node from;
    Node to;
    OperationId state;

    bool operator<(const Constraint& right) const {
        return std::tie(from, to, state.index) < std::tie(right.from, right.to, right.state.index);
    }
};

struct Topology {
    std::vector<std::string> names;
    std::unordered_map<std::string_view, Node> ordinals;
    std::vector<std::vector<OperationId>> members;
    std::vector<bool> writes;
    std::vector<Edge> data;
    std::vector<Constraint> dependencies;

    Topology(const Graph& graph, const EventOperations& events)
        : names(std::get<std::vector<std::string>>(*graph.metadata(kComputePartitionOrder))),
          members(names.size()), writes(names.size()) {
        for (Node node = 0; node < names.size(); ++node) ordinals.emplace(names[node], node);
        std::unordered_map<OperationId, std::vector<Node>, OperationIdHash> readers;
        std::map<int64_t, Node> effects;
        for (const auto op : graph.operations()) {
            const auto node = ownerOf(graph, op);
            if (!node) continue;
            members[*node].push_back(op);
            if (const auto state = readState(graph, op)) readers[state].push_back(*node);
            if (const auto order = core::readAttribute<int64_t>(graph, op, "grhsim.effectOrder"))
                effects.emplace(*order, *node);
            for (const auto value : graph.opOperands(op)) {
                if (const auto source = ownerOf(graph, graph.valueDef(value)); source && *source != *node)
                    data.emplace_back(*source, *node);
            }
        }
        std::sort(data.begin(), data.end());
        data.erase(std::unique(data.begin(), data.end()), data.end());
        for (const auto& [from, to] : data) dependencies.push_back({from, to, {}});
        std::optional<Node> previous;
        for (const auto& [order, node] : effects) {
            if (previous && *previous != node) dependencies.push_back({*previous, node, {}});
            previous = node;
        }
        for (auto& [state, nodes] : readers) {
            std::sort(nodes.begin(), nodes.end());
            nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
        }
        for (const auto& [index, entry] : events.states) {
            const auto& [state, ports] = entry;
            if (!ownerOf(graph, ports.front().op)) continue;
            previous.reset();
            for (const auto& port : ports) {
                const auto node = ownerOf(graph, port.op).value();
                if (previous == node) continue;
                writes[node] = true;
                if (previous) dependencies.push_back({*previous, node, state});
                previous = node;
                if (const auto found = readers.find(state); found != readers.end())
                    for (const auto reader : found->second)
                        if (reader != node) dependencies.push_back({reader, node, state});
            }
        }
        std::sort(dependencies.begin(), dependencies.end());
        dependencies.erase(std::unique(dependencies.begin(), dependencies.end(),
            [](const auto& left, const auto& right) {
                return left.from == right.from && left.to == right.to && left.state == right.state;
            }), dependencies.end());
    }

    std::optional<Node> ownerOf(const Graph& graph, OperationId op) const {
        if (!op) return std::nullopt;
        const auto path = ownerView(graph, op);
        if (path.size() != 3 || path[0] != "compute") return std::nullopt;
        return ordinals.at(path[1]);
    }
};

using Separated = std::unordered_set<OperationId, OperationIdHash>;

std::vector<std::vector<Node>> stronglyConnected(const Topology& topology, const Separated& separated) {
    const auto count = topology.names.size();
    std::vector<std::vector<Node>> next(count), prev(count);
    for (const auto& edge : topology.dependencies) {
        if (edge.state && separated.contains(edge.state)) continue;
        next[edge.from].push_back(edge.to);
        prev[edge.to].push_back(edge.from);
    }
    std::vector<bool> seen(count);
    std::vector<Node> finish;
    finish.reserve(count);
    std::vector<std::pair<Node, std::size_t>> stack;
    for (Node node = 0; node < count; ++node) {
        if (seen[node]) continue;
        seen[node] = true;
        stack.emplace_back(node, 0);
        while (!stack.empty()) {
            auto& [current, cursor] = stack.back();
            if (cursor == next[current].size()) {
                finish.push_back(current);
                stack.pop_back();
                continue;
            }
            const auto successor = next[current][cursor++];
            if (!seen[successor]) {
                seen[successor] = true;
                stack.emplace_back(successor, 0);
            }
        }
    }

    std::fill(seen.begin(), seen.end(), false);
    std::vector<std::vector<Node>> components;
    for (auto iter = finish.rbegin(); iter != finish.rend(); ++iter) {
        const auto node = *iter;
        if (seen[node]) continue;
        seen[node] = true;
        std::vector<Node> component{node};
        for (std::size_t cursor = 0; cursor < component.size(); ++cursor)
            for (const auto predecessor : prev[component[cursor]]) {
                if (seen[predecessor]) continue;
                seen[predecessor] = true;
                component.push_back(predecessor);
            }
        if (component.size() > 1) components.push_back(std::move(component));
    }
    return components;
}

Separated chooseNbaStates(const Graph& graph, const Topology& topology) {
    Separated separated;
    using Rank = std::tuple<bool, uint64_t, uint32_t>;
    std::unordered_map<OperationId, Rank, OperationIdHash> ranks;
    while (true) {
        const auto components = stronglyConnected(topology, separated);
        if (components.empty()) break;
        const auto invalid = components.size();
        std::vector<std::size_t> componentOf(topology.names.size(), invalid);
        for (std::size_t id = 0; id < components.size(); ++id)
            for (const auto node : components[id]) {
                if (!topology.writes[node])
                    throw std::logic_error("State anti-dependency cycle includes a non-write supernode " +
                                           topology.names[node]);
                componentOf[node] = id;
            }
        std::vector<OperationId> selected(components.size());
        for (const auto& edge : topology.dependencies) {
            const auto id = componentOf[edge.from];
            if (id == invalid || id != componentOf[edge.to] || !edge.state || separated.contains(edge.state))
                continue;
            const auto [rank, inserted] = ranks.try_emplace(edge.state);
            if (inserted) {
                const auto type = dialect::grh::stateLogicalType(graph, edge.state);
                rank->second = {!type.shape.empty(), type.width, edge.state.index};
            }
            if (!selected[id] || rank->second < ranks.at(selected[id])) selected[id] = edge.state;
        }
        for (const auto state : selected) {
            if (!state) throw std::logic_error("Cannot resolve cyclic Compute state constraints");
            separated.insert(state);
        }
    }
    return separated;
}

void separate(Graph& graph, const EventOperations& events, const Topology& topology,
              const Separated& separated) {
    if (separated.empty()) return;
    std::vector<OperationId> writers;
    std::vector<std::vector<OperationId>> pending(topology.names.size());
    std::unordered_set<OperationId, OperationIdHash> migrated;
    for (const auto& [index, item] : events.states) {
        if (!separated.contains(item.first)) continue;
        for (const auto& writer : item.second) {
            writers.push_back(writer.op);
            const auto node = topology.ownerOf(graph, writer.op).value();
            for (const auto operand : graph.opOperands(writer.op)) {
                const auto producer = graph.valueDef(operand);
                if (topology.ownerOf(graph, producer) == node && migrated.insert(producer).second)
                    pending[node].push_back(producer);
            }
        }
    }
    std::vector<std::string> inputOwners;
    for (Node node = 0; node < pending.size(); ++node) {
        auto& cone = pending[node];
        if (cone.empty()) continue;
        const auto name = topology.names[node] + "_nba_inputs";
        inputOwners.push_back(name);
        for (std::size_t i = 0; i < cone.size(); ++i) {
            const auto op = cone[i];
            for (const auto operand : graph.opOperands(op)) {
                const auto producer = graph.valueDef(operand);
                if (topology.ownerOf(graph, producer) == node && migrated.insert(producer).second)
                    cone.push_back(producer);
            }
        }
        for (const auto op : cone) {
            auto path = owner(graph, op);
            path[1] = name;
            graph.setAttr(op, kPartition, path);
        }
    }
    moveWritersToNba(graph, writers);
    auto names = std::get<std::vector<std::string>>(*graph.metadata(kComputePartitionOrder));
    names.insert(names.end(), std::make_move_iterator(inputOwners.begin()),
                 std::make_move_iterator(inputOwners.end()));
    std::unordered_set<std::string> used;
    for (const auto op : graph.operations()) {
        const auto path = ownerView(graph, op);
        if (path.size() == 3 && path[0] == "compute") used.emplace(path[1]);
    }
    std::erase_if(names, [&](const auto& name) { return !used.contains(name); });
    graph.setMetadata(kComputePartitionOrder, std::move(names));
}

struct ScalarWriteFolds {
    std::size_t states = 0, removed = 0, alreadyUnconditional = 0;
    std::size_t arrays = 0, latches = 0, multipleGates = 0, nba = 0, effects = 0, otherTypes = 0;
};

ScalarWriteFolds foldScalarWrites(Graph& graph, EventOperations& events) {
    namespace grh = dialect::grh;
    namespace sim = dialect::grhsim;
    ScalarWriteFolds counts;
    std::unordered_set<std::string> effectNodes;
    std::unordered_set<OperationId, OperationIdHash> effectDependent;
    std::vector<OperationId> pending;
    for (const auto op : graph.operations()) {
        if (operationEffect(graph, op) != OpEffect::External) continue;
        const auto path = ownerView(graph, op);
        if (path.size() == 3 && path[0] == "compute") effectNodes.emplace(path[1]);
        pending.push_back(op);
        effectDependent.insert(op);
    }
    for (std::size_t i = 0; i < pending.size(); ++i)
        for (const auto result : graph.opResults(pending[i]))
            for (const auto& use : graph.valueUsers(result))
                if (effectDependent.insert(use.operation).second) pending.push_back(use.operation);

    for (auto& [index, entry] : events.states) {
        auto& [state, writers] = entry;
        const auto first = writers.front();
        const auto last = writers.back();
        const auto type = grh::stateLogicalType(graph, state);
        if (graph.opKind(state) == grh::op::latch) { ++counts.latches; continue; }
        if (!type.shape.empty()) { ++counts.arrays; continue; }
        const auto path = owner(graph, last.op);
        if (path.front() == "nba") { ++counts.nba; continue; }
        if (std::ranges::any_of(writers, [&](const auto& writer) { return writer.gate != first.gate; })) {
            ++counts.multipleGates;
            continue;
        }
        if (effectNodes.contains(path[1]) ||
            std::ranges::any_of(writers, [&](const auto& writer) { return effectDependent.contains(writer.op); })) {
            ++counts.effects;
            continue;
        }
        if (type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState ||
            std::ranges::any_of(writers, [&](const auto& writer) {
                const auto args = graph.opOperands(writer.op);
                return std::ranges::any_of(args.subspan(1), [&](auto value) {
                    return graph.valueDomain(value) != LogicDomain::TwoState || !graph.valueShape(value).empty();
                });
            })) {
            ++counts.otherTypes;
            continue;
        }
        const auto constantEnable = [&](ValueId enable) -> std::optional<bool> {
            const auto bits = constantBits(graph, enable);
            if (!bits || bits->hasUnknown()) return std::nullopt;
            return !transform::detail::isZero(*bits);
        };

        // A full, unconditional write supersedes all the earlier writes.
        std::size_t begin = 0;
        ValueId next;
        for (std::size_t i = writers.size(); i-- > 0;) {
            const auto op = writers[i].op;
            const auto args = graph.opOperands(op);
            if (graph.opKind(op) == sim::op::registerWritePort && constantEnable(args[1]) == true) {
                next = args[2];
                begin = i + 1;
                break;
            }
        }
        if (writers.size() == 1 && begin == 1) {
            ++counts.alreadyUnconditional;
            continue;
        }
        const auto make = [&](OperationKind kind, const LogicalType& resultType, std::span<const ValueId> operands) {
            return makeOperation(graph, last.op, kind, resultType, operands, "split-compute-nba");
        };
        const auto regSymbol = readAttribute<std::string>(graph, last.op, "regSymbol").value();
        if (!next) {
            next = make(grh::op::registerReadPort, type, {});
            const auto read = graph.valueDef(next);
            graph.setAttr(read, "regSymbol", regSymbol);
            // This hold dependency observes the same state as the writer's comparison.
            graph.setAttr(read, "grhsim.writeHoldRead", true);
        }
        for (std::size_t i = begin; i < writers.size(); ++i) {
            const auto op = writers[i].op;
            const auto operands = graph.opOperands(op);
            const auto enable = operands[1];
            const auto enabled = constantEnable(enable);
            if (enabled == false) continue;
            auto data = operands[2];
            if (graph.opKind(op) == sim::op::registerWriteMaskPort) {
                const auto mask = operands[3];
                const auto inv = make(grh::op::bitNot, type, std::array{mask});
                const auto keep = make(grh::op::bitAnd, type, std::array{next, inv});
                const auto take = make(grh::op::bitAnd, type, std::array{data, mask});
                data = make(grh::op::bitOr, type, std::array{keep, take});
            }
            next = enabled == true ? data : make(grh::op::mux, type, std::array{enable, data, next});
        }

        const auto fire = graph.opOperands(last.op)[0];
        const auto enable = make(grh::op::constant, LogicalType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}}, {});
        graph.setAttr(graph.valueDef(enable), "constValue", std::string("1'b1"));
        if (graph.opKind(last.op) == sim::op::registerWriteMaskPort) {
            graph.eraseOperand(last.op, 3);
            graph.setOpKind(last.op, sim::op::registerWritePort);
        }
        rewirePartitionOperands(graph, last.op, std::array{fire, enable, next});
        // The original FIRRTL reset writer now supplies a mux arm.
        graph.eraseAttr(last.op, "firrtl.resetWriter");
        graph.setAttr(last.op, "grhsim.foldedWrite", true);
        for (const auto& writer : std::span(writers).first(writers.size() - 1)) {
            graph.mergeOpSemanticIds(last.op, writer.op);
            for (auto binding : graph.semanticBindingsForOperation(writer.op)) {
                binding.operation = last.op;
                if (binding.role == SemanticBindingRole::RegisterNext) binding.value = next;
                graph.addSemanticBinding(std::move(binding));
            }
            events.gateOf.erase(writer.op);
            graph.eraseOp(writer.op);
            ++counts.removed;
        }
        writers.assign(1, last);
        ++counts.states;
    }
    return counts;
}

void reorder(Graph& graph, const Topology& topology) {
    const auto count = topology.names.size();
    std::vector<std::size_t> degree(count);
    std::vector<std::vector<Node>> next(count);
    for (const auto& edge : topology.dependencies) {
        ++degree[edge.to];
        next[edge.from].push_back(edge.to);
    }
    using Ready = std::priority_queue<Node, std::vector<Node>, std::greater<Node>>;
    Ready writes, combination;
    const auto enqueue = [&](Node node) {
        (topology.writes[node] ? writes : combination).push(node);
    };
    for (Node node = 0; node < count; ++node)
        if (!degree[node]) enqueue(node);

    std::vector<std::string> order;
    order.reserve(count);
    std::vector<int64_t> ordinal(count);
    while (!writes.empty() || !combination.empty()) {
        auto& ready = writes.empty() ? combination : writes;
        const auto node = ready.top();
        ready.pop();
        ordinal[node] = static_cast<int64_t>(order.size());
        order.push_back(topology.names[node]);
        for (const auto successor : next[node])
            if (--degree[successor] == 0) enqueue(successor);
    }
    if (order.size() != count) throw std::logic_error("Compute ordering still has a cycle");

    const auto encode = [&](auto&& edges, auto endpoints) {
        std::vector<std::pair<int64_t, int64_t>> links;
        for (const auto& edge : edges) {
            const auto [from, to] = endpoints(edge);
            links.emplace_back(ordinal[from], ordinal[to]);
        }
        std::sort(links.begin(), links.end());
        links.erase(std::unique(links.begin(), links.end()), links.end());
        std::vector<int64_t> result;
        result.reserve(2 * links.size());
        for (const auto& [from, to] : links) {
            result.push_back(from);
            result.push_back(to);
        }
        return result;
    };
    graph.setMetadata(kComputePartitionOrder, std::move(order));
    graph.setMetadata(kActivityDataEdges, encode(topology.data, [](const auto& edge) { return edge; }));
    graph.setMetadata(kActivityDependencyEdges, encode(topology.dependencies,
        [](const auto& edge) { return Edge{edge.from, edge.to}; }));
}

NbaSchedule buildSchedule(const Graph& graph, const EventOperations& events) {
    NbaSchedule schedule;
    const auto order = std::get<std::vector<std::string>>(*graph.metadata(kComputePartitionOrder));
    const auto kinds = std::get<std::vector<std::string>>(*graph.metadata(kComputePartitionKinds));
    std::unordered_map<std::string_view, Node> ordinals;
    for (Node node = 0; node < order.size(); ++node) {
        ordinals.emplace(order[node], node);
        const auto kind = kinds[node] == "write" ? ComputeKind::Write :
                          kinds[node] == "call" ? ComputeKind::Call : ComputeKind::Combination;
        schedule.compute.push_back({order[node], kind, std::nullopt});
    }
    for (const auto& [op, gate] : events.gateOf) {
        const auto path = ownerView(graph, op);
        if (path[0] == "compute") schedule.compute[ordinals.at(path[1])].gate = events.gates[gate];
    }

    const auto less = [&](const auto& left, const auto& right) {
        if (left.first != right.first) return left.first < right.first;
        const auto& a = events.gates[left.second];
        const auto& b = events.gates[right.second];
        if (a.unconditional != b.unconditional) return a.unconditional < b.unconditional;
        return std::lexicographical_compare(a.edges.begin(), a.edges.end(), b.edges.begin(), b.edges.end(), pulseLess);
    };
    std::map<std::pair<std::size_t, std::size_t>, std::vector<OperationId>, decltype(less)> blocks(less);
    for (const auto& [index, state] : events.states) {
        const auto& [target, writers] = state;
        if (ownerView(graph, writers.front().op)[0] != "nba") continue;
        const auto type = dialect::grh::stateLogicalType(graph, target);
        std::size_t priority = 0;
        std::map<uint64_t, uint64_t> writtenRanges;
        bool previousMayOverlap = false;
        for (const auto& writer : writers) {
            const auto range = type.shape.empty() ? std::nullopt : staticWriteRange(graph, writer.op, type);
            bool startLayer = previousMayOverlap;
            if (range && !startLayer) {
                const auto next = writtenRanges.lower_bound(range->first);
                startLayer = (next != writtenRanges.end() && next->first < range->second) ||
                    (next != writtenRanges.begin() && std::prev(next)->second > range->first);
            }
            if (startLayer || (!range && !writtenRanges.empty())) {
                ++priority;
                writtenRanges.clear();
            }
            if (range) writtenRanges.emplace(range->first, range->second);
            previousMayOverlap = !range;
            blocks[{priority, writer.gate}].push_back(writer.op);
        }
    }
    for (auto& [key, writers] : blocks) {
        const auto& gate = events.gates[key.second];
        std::ranges::sort(writers, {}, &OperationId::index);
        schedule.blocks.push_back({key.first, gate.edges, gate.unconditional, std::move(writers)});
    }
    schedule.stamp = DesignStamp::capture(graph);
    return schedule;
}

} // namespace

const NbaSchedule* findNbaSchedule(const core::SessionStore* session, const core::Graph& graph) {
    const auto key = scheduleKey(graph);
    if (!session || !session->contains(key)) return nullptr;
    const auto& schedule = core::requireSessionValue<NbaSchedule>(session, key);
    if (!schedule.stamp.matches(graph))
        throw std::invalid_argument("NBA schedule is stale. Run split-compute-nba for this graph.");
    return &schedule;
}

const NbaSchedule& requireNbaSchedule(const core::SessionStore* session, const core::Graph& graph) {
    const auto* schedule = findNbaSchedule(session, graph);
    if (!schedule) throw std::invalid_argument("Missing NBA schedule. Run split-compute-nba for this graph.");
    return *schedule;
}

SplitComputeNbaPass::SplitComputeNbaPass(std::string top, bool foldScalarWrites)
    : core::Pass("split-compute-nba", "split-compute-nba", "Schedule in-place writes and NBA publication"),
      top_(std::move(top)), foldScalarWrites_(foldScalarWrites) {}

core::PassResult SplitComputeNbaPass::run() {
    core::PassResult result;
    Graph* graph = nullptr;
    try {
        if (!session()) throw std::invalid_argument("Compute/NBA split requires a session");
        graph = &partitionGraph(design(), top_, session());
        const auto stage = simulationStage(*graph);
        if ((stage != "activity-partitioned" && stage != "nba-partitioned") || !graph->metadata(kEventActivity))
            throw std::invalid_argument("Compute/NBA split requires event activity-partition");
        auto events = takeEventOperations(*session(), *graph);
        if (stage == "activity-partitioned") {
            result.changed = true;
            const Topology topology(*graph, events);
            const auto separated = chooseNbaStates(*graph, topology);
            separate(*graph, events, topology, separated);
            if (foldScalarWrites_) {
                const auto folds = foldScalarWrites(*graph, events);
                logInfo("Scalar write folds: states=" + std::to_string(folds.states) +
                        " removed=" + std::to_string(folds.removed) +
                        " alreadyUnconditional=" + std::to_string(folds.alreadyUnconditional) +
                        " arrays=" + std::to_string(folds.arrays) + " latches=" + std::to_string(folds.latches) +
                        " multipleGates=" + std::to_string(folds.multipleGates) + " nba=" + std::to_string(folds.nba) +
                        " effects=" + std::to_string(folds.effects) + " otherTypes=" + std::to_string(folds.otherTypes));
            }
            if (separated.empty() && !foldScalarWrites_) reorder(*graph, topology);
            else reorder(*graph, Topology(*graph, events));
            graph->setMetadata(kNbaPartitioned, true);
            recordEventPartitions(*graph, events);
            verifyPartitionResult(*graph, session(), /*eventPartitionsRecorded=*/true);
            logInfo("NBA read/write cycle states=" + std::to_string(separated.size()) +
                    " interleaved writer states=" + std::to_string(events.interleaved.size()));
        }
        auto schedule = buildSchedule(*graph, events);
        session()->insert_or_assign(scheduleKey(*graph),
            std::make_unique<core::SessionSlotValue<NbaSchedule>>(std::move(schedule)));
    } catch (const std::exception& exception) {
        if (graph && result.changed) markExecutionFailed(*graph, id());
        error(exception.what(), graph ? graph->symbol() : std::string{});
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform::grhsim
