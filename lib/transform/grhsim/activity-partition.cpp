#include "transform/grhsim/activity-partition.hpp"

#include "dialect/grh/ops.hpp"
#include "partition-internal.hpp"

#include <compare>
#include <deque>
#include <fstream>
#include <limits>
#include <numeric>
#include <optional>

namespace wolvrix::lib::transform::grhsim {
namespace {

using namespace core;
using namespace detail;
using NodeId = uint32_t;
using SuperId = uint32_t;
constexpr uint32_t absent = std::numeric_limits<uint32_t>::max();
constexpr std::size_t coarsenLimit = 7000;
constexpr std::size_t siblingLimit = 30;
struct ComputeNode {
    std::vector<OperationId> operations;
    SemanticId semantic = 0;
    std::optional<NodeId> condition;
    std::string_view special;
    bool state = false;
};

struct Edge {
    NodeId from;
    NodeId to;
    bool data;
    friend auto operator<=>(const Edge&, const Edge&) = default;
};

struct ComputeGraph {
    std::vector<ComputeNode> nodes;
    std::vector<Edge> edges;
};

struct Supernode {
    std::vector<NodeId> members;
    std::set<SuperId> prev, next;
    std::set<SuperId> depPrev, depNext;
    std::string_view special;
};

// IDs survive contractions so that a trace can replay transfers by identity.
class Supergraph {
public:
    explicit Supergraph(const ComputeGraph& graph) : nodes(graph.nodes.size()), order(nodes.size()) {
        std::iota(order.begin(), order.end(), 0);
        for (const auto id : order) {
            nodes[id].members.push_back(id);
            nodes[id].special = graph.nodes[id].special;
        }
        for (const auto& edge : graph.edges) connect(edge.from, edge.to, edge.data);
    }

    std::vector<Supernode> nodes;
    std::vector<SuperId> order;

    bool sort() {
        std::vector<std::size_t> remaining(nodes.size());
        std::vector<SuperId> ready, sorted;
        for (const auto id : order) {
            remaining[id] = nodes[id].depPrev.size();
            if (!remaining[id]) ready.push_back(id);
        }
        while (!ready.empty()) {
            const auto id = ready.back();
            ready.pop_back();
            sorted.push_back(id);
            for (const auto next : nodes[id].depNext)
                if (--remaining[next] == 0) ready.push_back(next);
        }
        if (sorted.size() != order.size()) return false;
        order = std::move(sorted);
        return true;
    }

    void compact() {
        std::erase_if(order, [&](SuperId id) { return nodes[id].members.empty(); });
    }

    void merge(SuperId source, SuperId target, bool prepend = false) {
        auto& from = nodes[source];
        auto& into = nodes[target];
        for (const auto prev : from.depPrev) {
            const bool data = from.prev.contains(prev);
            nodes[prev].next.erase(source);
            nodes[prev].depNext.erase(source);
            connect(prev, target, data);
        }
        for (const auto next : from.depNext) {
            const bool data = from.next.contains(next);
            nodes[next].prev.erase(source);
            nodes[next].depPrev.erase(source);
            connect(target, next, data);
        }
        into.members.insert(prepend ? into.members.begin() : into.members.end(),
                            from.members.begin(), from.members.end());
        from = {};
    }

private:
    void connect(SuperId from, SuperId to, bool data) {
        if (from == to) return;
        nodes[from].depNext.insert(to);
        nodes[to].depPrev.insert(from);
        if (data) {
            nodes[from].next.insert(to);
            nodes[to].prev.insert(from);
        }
    }
};

class Trace {
public:
    explicit Trace(const std::filesystem::path& path) {
        if (path.empty()) return;
        file_.open(path);
        if (!file_) throw std::invalid_argument("Cannot write Compute partition trace: " + path.string());
    }

    explicit operator bool() const noexcept { return file_.is_open(); }

    template<class... Fields>
    void row(std::string_view kind, const Fields&... fields) {
        if (!*this) return;
        file_ << kind;
        ((file_ << '\t' << fields), ...);
        file_ << '\n';
    }

    template<class Range>
    static std::string list(const Range& values) {
        std::string result;
        for (const auto value : values) {
            if (!result.empty()) result += ',';
            result += std::to_string(value);
        }
        return result;
    }

    static std::string escaped(std::string_view input) {
        std::string result;
        for (const char c : input) {
            switch (c) {
                case '\\': result += "\\\\"; break;
                case '\n': result += "\\n"; break;
                case '\r': result += "\\r"; break;
                case '\t': result += "\\t"; break;
                default: result += c; break;
            }
        }
        return result;
    }

    void snapshot(std::string_view stage, const Supergraph& graph) {
        if (!*this) return;
        for (std::size_t ordinal = 0; ordinal < graph.order.size(); ++ordinal) {
            const auto id = graph.order[ordinal];
            const auto& node = graph.nodes[id];
            row("super", stage, ordinal, id, !node.special.empty(), list(node.members));
            for (const auto to : node.depNext)
                row("edge", stage, id, to, node.next.contains(to) ? "data" : "order");
        }
    }

    void decision(std::string_view rule, const Supergraph& graph, SuperId source,
                  SuperId target, std::string_view reason, bool prepend = false) {
        if (!*this) return;
        const auto& from = graph.nodes[source];
        const auto& into = graph.nodes[target];
        row("decision", sequence_++, rule, source, target, reason, prepend ? "prepend" : "append",
            from.members.size(), into.members.size(), list(from.prev), list(from.next),
            list(from.depPrev), list(from.depNext), list(into.depPrev), list(into.depNext));
    }

    void finish() {
        if (*this) {
            file_.close();
            if (!file_) throw std::runtime_error("Failed writing Compute partition trace");
        }
    }

private:
    std::ofstream file_;
    uint64_t sequence_ = 0;
};

// SCCs in the Node quotient can arise from non-contiguous source ownership
// even when the original op graph is acyclic.
std::vector<bool> cyclicNodes(const Supergraph& graph) {
    struct Frame {
        NodeId node;
        std::set<SuperId>::const_iterator next;
    };
    std::vector<bool> seen(graph.nodes.size()), cyclic(graph.nodes.size());
    std::vector<NodeId> finish;
    std::vector<Frame> pending;
    const auto descend = [&](NodeId node) {
        seen[node] = true;
        pending.push_back({node, graph.nodes[node].depNext.begin()});
    };
    for (const auto start : graph.order) {
        if (seen[start]) continue;
        descend(start);
        while (!pending.empty()) {
            auto& frame = pending.back();
            if (frame.next == graph.nodes[frame.node].depNext.end()) {
                finish.push_back(frame.node);
                pending.pop_back();
            } else {
                const auto next = *frame.next++;
                if (!seen[next]) descend(next);
            }
        }
    }
    std::fill(seen.begin(), seen.end(), false);
    std::vector<NodeId> component;
    for (auto it = finish.rbegin(); it != finish.rend(); ++it) {
        if (seen[*it]) continue;
        component.assign(1, *it);
        seen[*it] = true;
        for (std::size_t cursor = 0; cursor < component.size(); ++cursor) {
            for (const auto prev : graph.nodes[component[cursor]].depPrev) {
                if (!seen[prev]) {
                    seen[prev] = true;
                    component.push_back(prev);
                }
            }
        }
        if (component.size() > 1)
            for (const auto node : component) cyclic[node] = true;
    }
    return cyclic;
}

class NodeBuilder {
public:
    NodeBuilder(const Graph& graph, std::span<const OperationId> topo, bool isolateRisingCalls)
        : graph_(graph), topo_(topo), tree_(graph.semanticTree()), isolateRisingCalls_(isolateRisingCalls) {
        uint32_t last = 0;
        for (const auto op : topo) last = std::max(last, op.index);
        nodeOf_.resize(static_cast<std::size_t>(last) + 1, absent);
        if (tree_) primary_.resize(tree_->nextNodeId(), absent);
    }

    std::pair<ComputeGraph, Supergraph> build(Trace& trace) {
        auto graph = initialGraph({});
        Supergraph clusters(graph);
        std::vector<bool> split;
        if (!clusters.sort()) {
            const auto cyclic = cyclicNodes(clusters);
            split.resize(topo_.size());
            for (std::size_t i = 0; i < split.size(); ++i) split[i] = cyclic[nodeOf_[topo_[i].index]];
            clusters = Supergraph(ComputeGraph{});
            graph = {};
            graph = initialGraph(split);
            clusters = Supergraph(graph);
            if (!clusters.sort())
                throw std::invalid_argument("Compute Node quotient has a scheduling cycle");
        }
        graph.edges = {};
        assignOwners(graph, clusters, split);
        graph = compactGraph(graph, clusters, trace);
        clusters = Supergraph(graph);
        if (!clusters.sort()) throw std::logic_error("Compute Node ownership introduced a cycle");
        graph.edges = {};
        findConditions(graph);
        return {std::move(graph), std::move(clusters)};
    }

private:
    const Graph& graph_;
    std::span<const OperationId> topo_;
    const SemanticTree* tree_;
    bool isolateRisingCalls_;
    std::vector<NodeId> nodeOf_;
    std::vector<NodeId> primary_;
    std::map<SemanticId, std::vector<NodeId>> fragments_;
    std::vector<uint8_t> visited_;
    std::vector<NodeId> forward_, backward_;

    static bool isExternal(const Graph& graph, OperationId op) {
        return operationEffect(graph, op) == OpEffect::External;
    }

    std::string_view callPartitionKind(OperationId op) const {
        const auto kind = graph_.opKind(op);
        if (kind == dialect::grhsim::op::dpicCall) return "external-module";
        if (kind == dialect::grhsim::op::systemTask && isolateRisingCalls_ &&
            core::readAttribute<bool>(graph_, op, "eventDriven").value_or(false))
            return "rising-system-task";
        // An unclocked task executes on its own operand activity. Coarsening
        // with other Nodes would also execute it on unrelated activity.
        if (kind == dialect::grhsim::op::systemTask &&
            !core::readAttribute<bool>(graph_, op, "eventDriven").value() &&
            core::readAttribute<std::string>(graph_, op, "procKind") != "initial")
            return "unclocked-system-task";
        return {};
    }

    std::optional<NodeId> owner(OperationId op) const {
        if (!op || op.index >= nodeOf_.size() || nodeOf_[op.index] == absent) return std::nullopt;
        return nodeOf_[op.index];
    }

    void collectSemantics(OperationId op, std::vector<SemanticId>& ids) const {
        ids.clear();
        const auto append = [&](std::span<const SemanticId> items) {
            for (const auto id : items) {
                if (!tree_ || !tree_->contains(id))
                    throw std::invalid_argument("Invalid SemanticTree Node in Compute");
                ids.push_back(id);
            }
        };
        append(graph_.opSemanticIds(op));
        for (const auto value : graph_.opResults(op)) append(graph_.valueSemanticIds(value));
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    }

    ComputeGraph initialGraph(const std::vector<bool>& split) {
        ComputeGraph result;
        std::fill(primary_.begin(), primary_.end(), absent);
        std::vector<SemanticId> ids;
        std::unordered_map<OperationId, NodeId, OperationIdHash> stateNodes;
        for (uint32_t i = 0; i < topo_.size(); ++i) {
            const auto op = topo_[i];
            if (dialect::grhsim::isWriter(graph_.opKind(op))) {
                const auto target = dialect::grhsim::writerTarget(graph_, op);
                const auto [entry, inserted] = stateNodes.try_emplace(target, result.nodes.size());
                if (inserted) {
                    collectSemantics(target, ids);
                    const auto semantic = ids.size() == 1 ? ids.front() : SemanticId{};
                    result.nodes.push_back({{}, semantic, std::nullopt, {}, true});
                }
                nodeOf_[op.index] = entry->second;
                continue;
            }
            collectSemantics(op, ids);
            const bool external = isExternal(graph_, op);
            const auto special = callPartitionKind(op);
            const SemanticId semantic = ids.size() == 1 || (external && !ids.empty()) ? ids.front() : 0;
            auto id = static_cast<NodeId>(result.nodes.size());
            if (semantic && !external && special != "rising-system-task" && (split.empty() || !split[i])) {
                auto& primary = primary_[semantic];
                if (primary == absent) primary = id;
                id = primary;
            }
            if (id == result.nodes.size())
                result.nodes.push_back({{}, semantic, std::nullopt, special});
            nodeOf_[op.index] = id;
        }

        const auto add = [&](NodeId from, NodeId to, bool data) {
            if (from != to) result.edges.push_back({from, to, data});
        };
        std::map<int64_t, NodeId> effects;
        for (const auto op : topo_) {
            const auto to = nodeOf_[op.index];
            for (const auto value : graph_.opOperands(op))
                if (const auto producer = owner(graph_.valueDef(value))) add(*producer, to, true);
            if (const auto order = core::readAttribute<int64_t>(graph_, op, "grhsim.effectOrder"))
                effects.emplace(*order, to);
        }
        std::optional<NodeId> prior;
        for (const auto& [order, node] : effects) {
            if (prior) add(*prior, node, false);
            prior = node;
        }
        std::sort(result.edges.begin(), result.edges.end());
        result.edges.erase(std::unique(result.edges.begin(), result.edges.end()), result.edges.end());
        return result;
    }

    // An edge contraction in a DAG introduces a cycle exactly when the two
    // endpoints are also connected by a path through a third node.
    bool hasIndirectPath(const Supergraph& graph, NodeId from, NodeId to) {
        const auto& next = graph.nodes[from].depNext;
        const auto& prev = graph.nodes[to].depPrev;
        const bool direct = next.contains(to);
        if (next.size() == direct || prev.size() == direct) return false;

        forward_.assign(1, from);
        backward_.assign(1, to);
        visited_[from] = 1;
        visited_[to] = 2;
        std::size_t front = 0, back = 0;
        bool found = false;
        while (!found && front < forward_.size() && back < backward_.size()) {
            const bool forward = forward_.size() - front <= backward_.size() - back;
            const auto node = forward ? forward_[front++] : backward_[back++];
            const auto& neighbors = forward ? graph.nodes[node].depNext : graph.nodes[node].depPrev;
            const uint8_t side = forward ? 1 : 2;
            auto& queue = forward ? forward_ : backward_;
            for (const auto neighbor : neighbors) {
                if ((node == from && neighbor == to) || (node == to && neighbor == from)) continue;
                if (visited_[neighbor] == side) continue;
                if (visited_[neighbor]) { found = true; break; }
                visited_[neighbor] = side;
                queue.push_back(neighbor);
            }
        }
        for (const auto node : forward_) visited_[node] = 0;
        for (const auto node : backward_) visited_[node] = 0;
        return found;
    }

    bool attach(const ComputeGraph& compute, Supergraph& graph, NodeId source, NodeId target) {
        if (source == target) return true;
        if (target == absent || compute.nodes[target].state || !graph.nodes[target].special.empty()) return false;
        const auto& node = graph.nodes[source];
        if (node.depNext.contains(target)) {
            if (hasIndirectPath(graph, source, target)) return false;
        } else if (node.depPrev.contains(target)) {
            if (hasIndirectPath(graph, target, source)) return false;
        } else if (hasIndirectPath(graph, source, target) || hasIndirectPath(graph, target, source)) {
            return false;
        }
        graph.merge(source, target);
        return true;
    }

    void assignOwners(ComputeGraph& compute, Supergraph& graph, const std::vector<bool>& split) {
        visited_.resize(compute.nodes.size());
        std::vector<NodeId> unnamed;
        std::vector<SemanticId> ids;
        for (std::size_t i = 0; i < topo_.size(); ++i) {
            const auto op = topo_[i];
            const auto source = nodeOf_[op.index];
            auto& node = compute.nodes[source];
            if (node.state || isExternal(graph_, op) || !node.special.empty()) continue;
            if (node.semantic && (split.empty() || !split[i])) continue;
            collectSemantics(op, ids);
            if (ids.empty()) {
                unnamed.push_back(source);
                continue;
            }

            const auto adjacent = [&](const std::set<NodeId>& neighbors) {
                for (const auto target : neighbors) {
                    const auto semantic = compute.nodes[target].semantic;
                    if (std::binary_search(ids.begin(), ids.end(), semantic) && attach(compute, graph, source, target))
                        return true;
                }
                return false;
            };
            if (adjacent(graph.nodes[source].next) || adjacent(graph.nodes[source].prev)) continue;

            const auto useOwner = [&](SemanticId id) {
                if (attach(compute, graph, source, primary_[id])) return true;
                const auto found = fragments_.find(id);
                if (found == fragments_.end()) return false;
                return std::ranges::any_of(found->second, [&](NodeId target) { return attach(compute, graph, source, target); });
            };
            if (std::ranges::any_of(ids, useOwner)) continue;

            const auto unused = std::ranges::find_if(ids, [&](SemanticId id) { return primary_[id] == absent; });
            node.semantic = unused == ids.end() ? ids.front() : *unused;
            auto& primary = primary_[node.semantic];
            if (primary == absent) primary = source;
            else fragments_[node.semantic].push_back(source);
        }

        // Visit consumers first so a whole chain of unnamed helpers can follow
        // the named node that consumes it. Then try producers for the rest.
        const auto attachUnnamed = [&](NodeId source, const std::set<NodeId>& neighbors) {
            for (const auto target : neighbors)
                if (compute.nodes[target].semantic && attach(compute, graph, source, target)) return;
        };
        for (auto it = unnamed.rbegin(); it != unnamed.rend(); ++it)
            attachUnnamed(*it, graph.nodes[*it].next);
        for (const auto source : unnamed)
            if (!graph.nodes[source].members.empty()) attachUnnamed(source, graph.nodes[source].prev);
    }

    ComputeGraph compactGraph(const ComputeGraph& provisional, Supergraph& graph, Trace& trace) {
        ComputeGraph result;
        graph.compact();
        result.nodes.reserve(graph.order.size());
        std::vector<NodeId> compact(graph.nodes.size());
        for (const auto group : graph.order) {
            const auto id = static_cast<NodeId>(result.nodes.size());
            const auto& node = provisional.nodes[group];
            result.nodes.push_back({{}, node.semantic, std::nullopt, node.special, node.state});
            for (const auto member : graph.nodes[group].members) compact[member] = id;
        }
        for (const auto op : topo_) {
            auto& id = nodeOf_[op.index];
            id = compact[id];
            result.nodes[id].operations.push_back(op);
        }
        for (const auto group : graph.order)
            for (const auto target : graph.nodes[group].depNext)
                result.edges.push_back({compact[group], compact[target], graph.nodes[group].next.contains(target)});
        if (trace)
            for (const auto& [semantic, groups] : fragments_)
                for (const auto group : groups) {
                    const auto id = compact[group];
                    trace.row("fragment", id, result.nodes[id].operations.front().index, "cyclic-owner");
                }
        return result;
    }

    void findConditions(ComputeGraph& graph) const {
        for (NodeId id = 0; id < graph.nodes.size(); ++id) {
            auto& node = graph.nodes[id];
            if (!node.semantic || node.state || !node.special.empty()) continue;
            const auto anchors = graph_.semanticNodeAnchors(node.semantic);
            if (anchors.size() != 1 || !graph_.valueLogicalType(anchors.front()).shape.empty()) continue;
            auto op = graph_.valueDef(anchors.front());
            while (owner(op) == id && graph_.opKind(op) == dialect::grh::op::assign)
                op = graph_.valueDef(graph_.opOperands(op).front());
            if (owner(op) != id || graph_.opKind(op) != dialect::grh::op::mux ||
                !core::readAttribute<bool>(graph_, op, "firrtl.when").value_or(false))
                continue;
            const auto condition = graph_.opOperands(op).front();
            if (const auto from = owner(graph_.valueDef(condition)); from && *from != id)
                node.condition = from;
        }
    }
};

void sortOrThrow(Supergraph& graph) {
    if (!graph.sort()) throw std::logic_error("Compute partition contraction introduced a cycle");
}

// Like GSIM, prioritize a ready condition when its waiters are otherwise ready,
// then merge only the Nodes made ready by that condition.
void mergeWhen(Supergraph& graph, const ComputeGraph& compute, uint32_t limit, Trace& trace) {
    std::vector<std::vector<SuperId>> waiters(graph.nodes.size());
    for (const auto id : graph.order)
        if (compute.nodes[id].condition) waiters[*compute.nodes[id].condition].push_back(id);

    std::vector<std::size_t> pending(graph.nodes.size());
    for (const auto id : graph.order) pending[id] = graph.nodes[id].depPrev.size();
    std::deque<SuperId> ready, readyConditions;
    std::set<SuperId> waitingConditions;
    const auto enqueue = [&](SuperId id) {
        if (waiters[id].empty()) {
            ready.push_back(id);
            return;
        }
        const auto count = std::count_if(waiters[id].begin(), waiters[id].end(),
                                         [&](SuperId next) { return pending[next] == 1; });
        if (count >= 2) readyConditions.push_back(id);
        else waitingConditions.insert(id);
    };
    for (const auto id : graph.order) if (!pending[id]) enqueue(id);

    std::vector<std::vector<SuperId>> merges;
    while (!ready.empty() || !readyConditions.empty() || !waitingConditions.empty()) {
        const bool processingCondition = ready.empty();
        if (processingCondition && readyConditions.empty()) {
            readyConditions.push_back(*waitingConditions.begin());
            waitingConditions.erase(waitingConditions.begin());
        }
        auto& queue = processingCondition ? readyConditions : ready;
        const auto id = queue.front();
        queue.pop_front();
        std::vector<SuperId> group;
        for (const auto next : graph.nodes[id].depNext) {
            --pending[next];
            if (pending[next] == 1 && compute.nodes[next].condition) {
                const auto condition = *compute.nodes[next].condition;
                if (waitingConditions.erase(condition)) readyConditions.push_back(condition);
            }
            if (!pending[next]) {
                if (processingCondition && compute.nodes[next].condition == id) group.push_back(next);
                enqueue(next);
            }
        }
        if (group.size() > limit && group.size() > 1) merges.push_back(std::move(group));
        else if (trace)
            for (const auto next : group) trace.decision("mergeWhenNodes", graph, next, id, "threshold");
    }
    for (const auto& group : merges)
        for (const auto id : std::span(group).subspan(1)) {
            trace.decision("mergeWhenNodes", graph, id, group.front(), "merge");
            graph.merge(id, group.front());
        }
    graph.compact();
    sortOrThrow(graph);
}

void mergeDegreeOne(Supergraph& graph, bool outgoing, Trace& trace) {
    std::vector<std::size_t> ordinal(graph.nodes.size());
    for (std::size_t i = 0; i < graph.order.size(); ++i) ordinal[graph.order[i]] = i;
    const std::string_view rule = outgoing ? "mergeOut1" : "mergeIn1";
    const auto visit = [&](SuperId id) {
        const auto& source = graph.nodes[id];
        if (source.members.empty()) return;
        const auto& neighbors = outgoing ? source.next : source.prev;
        if (neighbors.size() != 1) {
            trace.decision(rule, graph, id, id, "degree");
            return;
        }
        const auto target = *neighbors.begin();
        const auto& destination = graph.nodes[target];
        if (!source.special.empty() || !destination.special.empty()) {
            trace.decision(rule, graph, id, target, "special");
            return;
        }
        if (destination.members.size() > coarsenLimit) {
            trace.decision(rule, graph, id, target, "capacity");
            return;
        }
        const auto& dependencies = outgoing ? source.depNext : source.depPrev;
        const bool obstructed = std::any_of(dependencies.begin(), dependencies.end(), [&](SuperId other) {
            return outgoing ? ordinal[other] < ordinal[target] : ordinal[other] > ordinal[target];
        });
        if (obstructed) {
            trace.decision(rule, graph, id, target, "dependency-order");
            return;
        }
        trace.decision(rule, graph, id, target, "merge", outgoing);
        graph.merge(id, target, outgoing);
    };
    if (outgoing)
        for (auto it = graph.order.rbegin(); it != graph.order.rend(); ++it) visit(*it);
    else
        for (const auto id : graph.order) visit(id);
    graph.compact();
}

void mergeSiblings(Supergraph& graph, Trace& trace) {
    using Parents = std::pair<std::vector<SuperId>, std::vector<SuperId>>;
    std::map<Parents, std::vector<SuperId>> groups;
    for (const auto id : graph.order) {
        const auto& node = graph.nodes[id];
        if (node.prev.empty() || !node.special.empty()) continue;
        groups[Parents{{node.prev.begin(), node.prev.end()},
                       {node.depPrev.begin(), node.depPrev.end()}}].push_back(id);
    }
    for (const auto& [parents, group] : groups) {
        auto target = group.front();
        for (const auto id : std::span(group).subspan(1)) {
            if (graph.nodes[target].members.size() >= siblingLimit) {
                trace.decision("mergeSublings", graph, id, target, "capacity");
                target = id;
                continue;
            }
            trace.decision("mergeSublings", graph, id, target, "merge");
            graph.merge(id, target);
        }
    }
    graph.compact();
    sortOrThrow(graph);
}

void initialPartition(Supergraph& graph, uint32_t limit, Trace& trace) {
    std::vector<uint32_t> ordinal(graph.nodes.size());
    for (uint32_t i = 0; i < graph.order.size(); ++i) ordinal[graph.order[i]] = i;
    const auto count = static_cast<uint32_t>(graph.order.size());
    std::vector<uint64_t> cost(count + 1, UINT64_MAX);
    std::vector<uint32_t> previous(count + 1);
    cost[0] = 0;
    for (uint32_t begin = 0; begin < count; ++begin) {
        uint64_t size = 0, edges = 0;
        for (uint32_t end = begin; end < count; ++end) {
            const auto& node = graph.nodes[graph.order[end]];
            size += node.members.size();
            if (end > begin && size > limit) break;
            edges += node.next.size();
            for (const auto prev : node.prev) if (ordinal[prev] >= begin) --edges;
            const auto candidate = cost[begin] + edges;
            const bool improves = candidate < cost[end + 1];
            trace.row("window", begin, end + 1, size, edges, candidate, improves);
            if (improves) {
                cost[end + 1] = candidate;
                previous[end + 1] = begin;
            }
        }
    }
    std::set<uint32_t> cuts{count};
    for (uint32_t end = count; end > 0; end = previous[end]) cuts.insert(previous[end]);
    for (uint32_t i = 0; i < count; ++i) if (!graph.nodes[graph.order[i]].special.empty()) {
        cuts.insert(i);
        cuts.insert(i + 1);
    }
    uint32_t begin = 0;
    for (const auto end : cuts) {
        if (begin == end) continue;
        trace.row("cut", begin, end, graph.order[begin]);
        const auto target = graph.order[begin];
        for (auto i = begin + 1; i < end; ++i) {
            const auto source = graph.order[i];
            trace.decision("graphInitPartition", graph, source, target, "merge");
            graph.merge(source, target);
        }
        begin = end;
    }
    graph.compact();
}

std::string traceName(const SemanticTree& tree, SemanticId id) {
    const auto path = tree.path(id);
    std::string name;
    for (std::size_t i = 1; i < path.size(); ++i) {
        if (i > 1) name += '.';
        name += path[i];
    }
    return name;
}

void identifyNodes(Trace& trace, const Graph& graph, const ComputeGraph& compute) {
    if (!trace) return;
    const auto* tree = graph.semanticTree();
    for (NodeId id = 0; id < compute.nodes.size(); ++id) {
        const auto& node = compute.nodes[id];
        trace.row("node", id, !node.special.empty());
        if (!node.special.empty()) trace.row("special", id, node.special);
        if (node.semantic)
            trace.row("semantic", id, node.semantic, Trace::escaped(traceName(*tree, node.semantic)));
        for (const auto op : node.operations) {
            trace.row("operation", id, op.index, op.generation);
            if (node.state)
                if (const auto reset = core::readAttribute<std::string>(graph, op, "firrtl.resetWriter"))
                    trace.row("reset-writer", node.semantic, node.semantic ? Trace::escaped(traceName(*tree, node.semantic)) : "",
                              op.index, *reset);
        }
    }
    if (tree) {
        for (const auto& use : graph.semanticBoundaryUses())
            trace.row("semantic-use", use.source, use.target, use.value.index, use.user.index, use.operandIndex, use.kind);
        for (const auto id : tree->nodeIds()) {
            const auto name = Trace::escaped(traceName(*tree, id));
            for (const auto op : graph.semanticNodeOperations(id)) {
                const auto path = ownerView(graph, op);
                if (path.empty() || path[0] != "compute") {
                    const auto role = path.empty() ? std::string_view{"declaration"} : path[0];
                    trace.row("excluded", id, name, op.index, role);
                    if (const auto reset = core::readAttribute<std::string>(graph, op, "firrtl.resetWriter"))
                        trace.row("reset-writer", id, name, op.index, *reset);
                }
            }
        }
    }
}

std::string partitionActivity(Graph& graph, const ActivityPartitionOptions& options, bool& changed) {
    constexpr std::array<std::string_view, 1> computeOwner{"compute"};
    const auto topo = topological(graph, [&](OperationId op) {
        return sameOwner(ownerView(graph, op), computeOwner) || dialect::grhsim::isWriter(graph.opKind(op));
    });
    Trace trace(options.trace);
    trace.row("graph", Trace::escaped(graph.symbol()),
              graph.semanticTree() ? Trace::escaped(graph.semanticTree()->sourceUnit()) : "",
              options.maxSupernodeNodes, options.mergeWhenSize, coarsenLimit, siblingLimit);
    trace.row("revision", WOLVRIX_GIT_SHA);
    auto [compute, clusters] = NodeBuilder(graph, topo, options.isolateRisingCalls).build(trace);
    identifyNodes(trace, graph, compute);
    trace.snapshot("entry", clusters);
    // Reset writers share a state Node with the other writes to their target.
    trace.snapshot("mergeResetAll", clusters);
    mergeWhen(clusters, compute, options.mergeWhenSize, trace);
    trace.snapshot("mergeWhenNodes", clusters);
    mergeDegreeOne(clusters, true, trace);
    trace.snapshot("mergeOut1", clusters);
    mergeDegreeOne(clusters, false, trace);
    trace.snapshot("mergeIn1", clusters);
    mergeSiblings(clusters, trace);
    trace.snapshot("mergeSublings", clusters);
    initialPartition(clusters, options.maxSupernodeNodes, trace);
    trace.snapshot("graphInitPartition", clusters);
    trace.finish();

    std::vector<std::string> executionOrder;
    executionOrder.reserve(clusters.order.size());
    std::vector<int64_t> ordinals(clusters.nodes.size());
    for (std::size_t ordinal = 0; ordinal < clusters.order.size(); ++ordinal)
        ordinals[clusters.order[ordinal]] = static_cast<int64_t>(ordinal);
    std::vector<int64_t> dataEdges, dependencyEdges;
    changed = true;
    for (const auto super : clusters.order) {
        auto& key = executionOrder.emplace_back("sn_" + std::to_string(super));
        const auto& cluster = clusters.nodes[super];
        for (const auto node : cluster.members) {
            const Owner path{"compute", key, "node_" + std::to_string(node)};
            for (const auto op : compute.nodes[node].operations) graph.setAttr(op, kPartition, path);
        }
        for (const auto to : cluster.depNext) {
            dependencyEdges.push_back(ordinals[super]);
            dependencyEdges.push_back(ordinals[to]);
            if (cluster.next.contains(to)) {
                dataEdges.push_back(ordinals[super]);
                dataEdges.push_back(ordinals[to]);
            }
        }
    }
    graph.setMetadata(kComputePartitionOrder, std::move(executionOrder));
    graph.setMetadata(kActivityDataEdges, std::move(dataEdges));
    graph.setMetadata(kActivityDependencyEdges, std::move(dependencyEdges));
    return "compute_nodes=" + std::to_string(compute.nodes.size()) +
           " supernodes=" + std::to_string(clusters.order.size());
}

} // namespace

ActivityPartitionPass::ActivityPartitionPass(ActivityPartitionOptions options)
    : core::Pass("activity-partition", "activity-partition", "Partition Compute logic and state writes"),
      options_(std::move(options)) {}

core::PassResult ActivityPartitionPass::run() {
    core::PassResult result;
    Graph* graph = nullptr;
    try {
        if (!options_.maxSupernodeNodes) throw std::invalid_argument("Compute supernode capacity must be positive");
        graph = &partitionGraph(design(), options_.top);
        const auto stage = simulationStage(*graph);
        if (stage != "event-output-split" && stage != "compute-commit-split")
            throw std::invalid_argument("Activity partitioning requires split-event-output");

        const auto summary = partitionActivity(*graph, options_, result.changed);
        graph->eraseMetadata("grhsim.computeCommitSplit");
        graph->setMetadata(kActivityPartitioned, true);
        verifyPartitionResult(*graph);
        logInfo(summary);
    } catch (const std::exception& exception) {
        if (graph && result.changed) markExecutionFailed(*graph, id());
        error(exception.what(), graph ? graph->symbol() : std::string{});
        result.failed = true;
    }
    return result;
}

EventFreeActivityPartitionPass::EventFreeActivityPartitionPass(ActivityPartitionOptions options)
    : core::Pass("event-free-activity-partition", "event-free-activity-partition",
                 "Partition a single-clock graph for one rising-edge traversal"), options_(std::move(options)) {}

core::PassResult EventFreeActivityPartitionPass::run() {
    core::PassResult result;
    Graph* graph = nullptr;
    try {
        if (!options_.maxSupernodeNodes) throw std::invalid_argument("Compute supernode capacity must be positive");
        graph = &partitionGraph(design(), options_.top);
        const auto stage = simulationStage(*graph);
        if (stage == "event-free-activity-partitioned") return result; // Frozen topology is self-contained.
        if (stage != "converted" || !isEventFreeModel(*graph))
            throw std::invalid_argument("event-free-activity-partition requires a converted single-clock model");
        assignPhaseOwners(*graph, false, result.changed);
        const auto summary = partitionActivity(*graph, options_, result.changed);
        graph->setMetadata(kEventFreeActivityPartitioned, true);
        verifyPartitionResult(*graph);
        logInfo(summary);
    } catch (const std::exception& exception) {
        if (graph && result.changed) markExecutionFailed(*graph, id());
        error(exception.what(), graph ? graph->symbol() : std::string{});
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform::grhsim
