#include "transform/grhsim-partition/mtask.hpp"

#include "core/op_definition.hpp"
#include "effect-census.hpp"
#include "slang/util/Hash.h"
#include "transform/grhsim-guide/size.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <numeric>
#include <queue>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace wolvrix::lib::transform::partition {

uint64_t computeNodeCost(const core::Graph& graph, const Node& node) {
    uint64_t cost = 4;
    for (auto op : node.members)
        cost += guide::estimateEmissionSize(graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(1);
    return cost;
}

namespace {
using namespace core;
using Ids = std::vector<NodeId>;

struct Cluster {
    Ids members, pred, succ;
    uint64_t cost = 0, distTop = 0, distTail = 0;
    std::size_t level = 0;
    std::size_t part = 0;
};

struct Dag {
    std::vector<Cluster> nodes;
    Ids order;
    // Repeated entries count distinct nets, even after the DAG is contracted.
    std::vector<Ids> incoming, outgoing;

    void updateSpan() {
        for (auto u : order) {
            nodes[u].distTop = 0;
            for (auto p : nodes[u].pred)
                nodes[u].distTop = std::max(nodes[u].distTop, nodes[p].distTop + nodes[p].cost);
        }
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const auto u = *it;
            nodes[u].distTail = 0;
            for (auto v : nodes[u].succ)
                nodes[u].distTail = std::max(nodes[u].distTail, nodes[v].cost + nodes[v].distTail);
        }
    }

    void rebuild() {
        // Scan by id in both directions to canonicalize the sibling signatures.
        Ids seen(nodes.size(), noNode);
        for (NodeId u = 0; u < nodes.size(); ++u) {
            for (auto v : nodes[u].succ) {
                if (seen[v] != u)
                    nodes[v].pred.push_back(u);
                seen[v] = u;
            }
            nodes[u].succ.clear();
        }
        for (NodeId v = 0; v < nodes.size(); ++v)
            for (auto u : nodes[v].pred)
                nodes[u].succ.push_back(v);

        Ids pending(nodes.size());
        order.clear();
        for (NodeId u = 0; u < nodes.size(); ++u) {
            auto& node = nodes[u];
            node.level = 0;
            pending[u] = node.pred.size();
            if (!node.members.empty() && !pending[u])
                order.push_back(u);
        }
        for (std::size_t i = 0; i < order.size(); ++i) {
            const auto u = order[i];
            for (auto v : nodes[u].succ) {
                nodes[v].level = std::max(nodes[v].level, nodes[u].level + 1);
                if (!--pending[v])
                    order.push_back(v);
            }
        }
        if (std::ranges::any_of(pending, [](auto n) { return n != 0; }))
            throw std::invalid_argument("Cyclic MTask dependency graph");
        updateSpan();
    }
};

// Rebuild the two order chains over the surviving boxes. A skipped
// writer or effect may have been the only link between two live tasks.
template<typename Keep, typename Add>
void visitEdges(const Graph& graph, const Schedule& schedule, Keep keep, Add add) {
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode || !keep(row.producer)) continue;
        for (auto v : row.consumers)
            if (keep(v)) add(row.producer, v, row.consumers.size(), false);
    }
    for (const auto& state : schedule.states) {
        for (auto reader : state.readers) {
            if (!keep(reader)) continue;
            for (auto writer : state.writers)
                if (keep(writer)) add(reader, writer, state.readers.size() * state.writers.size(), true);
        }
        NodeId previous = noNode;
        for (auto writer : state.writers) {
            if (!keep(writer)) continue;
            if (previous != noNode) add(previous, writer, 1, false);
            previous = writer;
        }
    }
    std::unordered_map<OperationId, NodeId, OperationIdHash> effects;
    for (auto u : schedule.compute) {
        if (!keep(u)) continue;
        for (auto op : schedule.nodes[u].members)
            if (operationEffect(graph, op) == OpEffect::External)
                effects.emplace(op, u);
    }
    NodeId previous = noNode;
    for (auto op : orderedEffects(graph)) {
        const auto it = effects.find(op);
        if (it == effects.end() || relaxEffectOrder(graph, op, schedule.threadsDpi)) continue;
        if (previous != noNode) add(previous, it->second, 1, false);
        previous = it->second;
    }
}

Dag supernodes(const Graph& graph, const Schedule& schedule, MTaskSchedule& plan) {
    Dag dag;
    dag.nodes.resize(schedule.nodes.size());
    dag.incoming.resize(dag.nodes.size());
    dag.outgoing.resize(dag.nodes.size());
    for (auto u : schedule.compute) {
        if (u >= dag.nodes.size() || !schedule.nodes[u].snEvent || !dag.nodes[u].members.empty())
            throw std::invalid_argument("Invalid Compute supernode in MTask input");
        auto& node = dag.nodes[u];
        node.members.push_back(u);
        node.cost = computeNodeCost(graph, schedule.nodes[u]);
        plan.totalCost += node.cost;
    }
    const auto add = [&](NodeId u, NodeId v, std::size_t fanout, bool) {
        if (u == noNode || u == v)
            return;
        if (u >= dag.nodes.size() || v >= dag.nodes.size())
            throw std::invalid_argument("Invalid MTask dependency");
        dag.nodes[u].succ.push_back(v);
        if (fanout <= 32) {
            dag.incoming[v].push_back(u);
            dag.outgoing[u].push_back(v);
        }
    };
    visitEdges(graph, schedule, [](NodeId) { return true; }, add);
    dag.rebuild();
    // Bound the estimated publication work of broadcast nodes.
    for (auto& node : dag.nodes) {
        const auto extra = 64 * std::min<std::size_t>(8, node.succ.size() / 8);
        node.cost += extra;
        plan.totalCost += extra;
    }
    dag.updateSpan();
    return dag;
}

// Each sweep maps a node directly to its surviving representative. Rebuild
// adjacency once per sweep instead of moving edges after each contraction.
template<typename Sweep>
void contract(Dag& dag, std::size_t target, uint64_t cap, uint64_t cpCap, Sweep sweep) {
    auto count = dag.order.size();
    if (count <= target)
        return;
    auto& nodes = dag.nodes;
    Ids owner(nodes.size());
    std::iota(owner.begin(), owner.end(), NodeId{0});
    sweep([&](NodeId u, NodeId into) {
        const auto root = owner[into];
        const auto newCost = nodes[u].cost + nodes[root].cost;
        const auto newTop = std::max(nodes[u].distTop, nodes[root].distTop);
        const auto newTail = std::max(nodes[u].distTail, nodes[root].distTail);
        if (count == target || newCost > cap || newTop + newCost + newTail > cpCap)
            return false;
        owner[u] = root;
        nodes[root].cost = newCost;
        nodes[root].distTop = newTop;
        nodes[root].distTail = newTail;
        --count;
        return true;
    });
    if (count == dag.order.size())
        return;

    std::vector<Cluster> next(nodes.size());
    for (auto u : dag.order) {
        auto& group = next[owner[u]];
        group.cost = nodes[owner[u]].cost;
        group.part = nodes[owner[u]].part;
        group.members.insert(group.members.end(), nodes[u].members.begin(), nodes[u].members.end());
        for (auto v : nodes[u].succ)
            if (owner[u] != owner[v])
                group.succ.push_back(owner[v]);
    }
    nodes.swap(next);
    dag.rebuild();
}

// Scan the undirected votes in topological order. The labels fit in one
// byte even for the maximum thread count (0..255).
void place(Dag& dag, std::size_t threads, uint64_t total) {
    std::vector<uint8_t> part(dag.nodes.size());
    std::vector<uint64_t> load(threads), votes(threads), cost;
    Ids offsets{0}, neighbors;
    uint64_t prefix = 0;
    for (auto u : dag.order) {
        const auto weight = dag.nodes[u].cost;
        part[u] = static_cast<uint8_t>(std::min<uint64_t>(threads - 1, prefix * threads / total));
        load[part[u]] += weight;
        prefix += weight;
        cost.push_back(weight);
        for (const auto* row : {&dag.incoming[u], &dag.outgoing[u]})
            neighbors.insert(neighbors.end(), row->begin(), row->end());
        offsets.push_back(neighbors.size());
    }
    dag.outgoing.clear();
    const auto limit = total / threads * 105 / 100;
    for (unsigned pass = 0; pass < 10; ++pass) {
        bool changed = false;
        for (std::size_t i = 0; i < dag.order.size(); ++i) {
            const auto k = pass % 2 ? i : dag.order.size() - i - 1;
            auto& home = part[dag.order[k]];
            std::ranges::fill(votes, 0);
            for (auto j = offsets[k]; j < offsets[k + 1]; ++j)
                ++votes[part[neighbors[j]]];
            std::size_t best = home;
            for (std::size_t t = 0; t < threads; ++t)
                if (votes[t] > votes[best] && load[t] + cost[k] <= limit)
                    best = t;
            if (best != home) {
                load[home] -= cost[k];
                load[best] += cost[k];
                home = static_cast<uint8_t>(best);
                changed = true;
            }
        }
        if (!changed) break;
    }
    for (auto u : dag.order) dag.nodes[u].part = part[u];
}

void cacheBisection(const Schedule& schedule, Dag& dag, uint64_t total, bool refine);

void splitWideTasks(const Graph& graph, const Schedule& schedule, Dag& dag,
                    const std::vector<uint64_t>& costs, uint64_t total) {
    const auto threads = schedule.simThreads;
    const auto wide = [&](NodeId task) {
        const auto& item = dag.nodes[task];
        return item.cost >= total / (48 * threads) && item.pred.size() >= threads && item.succ.size() >= threads;
    };
    if (std::ranges::none_of(dag.order, wide)) return;

    Ids owner(costs.size());
    std::vector<Cluster> next(costs.size());
    for (auto task : dag.order) {
        const auto& item = dag.nodes[task];
        bool split = wide(task);
        auto target = split ? item.members.front() : task;
        for (auto member : item.members) {
            if (split && next[target].cost >= (item.cost + 1) / 2) {
                split = false;
                target = member;
            }
            owner[member] = target;
            auto& group = next[target];
            group.part = item.part;
            group.cost += costs[member];
            group.members.push_back(member);
        }
    }
    visitEdges(graph, schedule, [](NodeId) { return true; }, [&](NodeId source, NodeId dest, std::size_t, bool) {
        if (owner[source] != owner[dest]) next[owner[source]].succ.push_back(owner[dest]);
    });
    dag.nodes.swap(next);
    dag.rebuild();
}

void reducePredecessors(std::vector<Ids>& pred) {
    // Visit candidates latest first. Once a producer is retained, its
    // ancestors are redundant. The reduced rows below id are already final.
    Ids seen(pred.size(), noNode), stack;
    for (NodeId id = 0; id < pred.size(); ++id) {
        auto& row = pred[id];
        if (row.empty()) continue;
        std::ranges::sort(row, std::greater{});
        if (row.front() >= id) throw std::invalid_argument("Non-topological MTask projection");
        const auto first = row.back();
        auto out = row.begin();
        for (auto p : row) {
            if (seen[p] == id) continue;
            *out++ = p;
            stack.push_back(p);
            seen[p] = id;
            while (!stack.empty()) {
                const auto v = stack.back();
                stack.pop_back();
                for (auto ancestor : pred[v]) {
                    if (ancestor < first) break;
                    if (seen[ancestor] == id) continue;
                    seen[ancestor] = id;
                    stack.push_back(ancestor);
                }
            }
        }
        row.erase(out, row.end());
    }
}

struct BoxInput {
    NodeId source;
    bool war;
};

struct SplitLinks {
    Ids before;
    std::vector<Ids> producers;
};

std::vector<SplitLinks> splitLinks(const std::vector<Ids>& groups, const Ids& owner,
                                   const std::vector<std::vector<BoxInput>>& inputs,
                                   std::span<const NodeId> remoteParts) {
    std::vector<Ids> pred(groups.size());
    for (NodeId task = 0; task < groups.size(); ++task) {
        for (auto member : groups[task]) {
            for (auto edge : inputs[member]) {
                const auto source = owner[edge.source];
                if (source != task) pred[task].push_back(source);
            }
        }
    }
    reducePredecessors(pred);
    std::vector<SplitLinks> links(groups.size());
    Ids depth(groups.size()), mixed(groups.size(), noNode), selected(groups.size(), noNode);
    for (NodeId task = 0; task < groups.size(); ++task) {
        if (remoteParts.empty()) {
            for (auto member : groups[task])
                for (auto edge : inputs[member])
                    if (!edge.war) mixed[owner[edge.source]] = task;
        }
        auto& before = links[task].before;
        for (auto source : pred[task]) {
            if (remoteParts.empty()) {
                if (mixed[source] == task) continue;
                before.push_back(source);
            } else {
                depth[task] = std::max(depth[task], depth[source] + 1);
                if (remoteParts[groups[source].front()] == remoteParts[groups[task].front()]) continue;
                if (before.empty()) before.push_back(source);
                else if (depth[source] > depth[before.front()]) before.front() = source;
            }
            links[source].producers.emplace_back();
            selected[source] = task;
        }
        for (auto member : groups[task]) {
            for (auto edge : inputs[member]) {
                const auto source = owner[edge.source];
                if (selected[source] == task) links[source].producers.back().push_back(edge.source);
            }
        }
    }
    return links;
}

void splitDependentTasks(const Graph& graph, const Schedule& schedule, Dag& dag,
                         const std::vector<uint64_t>& costs) {
    const auto budget = 128 * schedule.simThreads;
    if (schedule.cacheGroups != 2 || dag.order.size() >= budget) return;

    std::vector<std::vector<BoxInput>> inputs(costs.size());
    visitEdges(graph, schedule, [](NodeId) { return true; },
               [&](NodeId source, NodeId dest, std::size_t, bool war) {
                   if (source != dest) inputs[dest].push_back({source, war});
               });

    std::vector<Ids> groups;
    Ids parts(costs.size()), owner(costs.size());
    for (auto task : dag.order) {
        groups.push_back(dag.nodes[task].members);
        for (auto member : groups.back()) parts[member] = dag.nodes[task].part;
    }
    std::vector<bool> late(costs.size()), best(costs.size());
    std::span<const NodeId> remoteParts;
    if (schedule.states.empty()) remoteParts = parts;
    while (groups.size() < budget) {
        for (NodeId task = 0; task < groups.size(); ++task)
            for (auto member : groups[task]) owner[member] = task;
        const auto links = splitLinks(groups, owner, inputs, remoteParts);
        std::vector<Ids> next;
        auto remaining = budget - groups.size();
        for (NodeId task = 0; task < groups.size(); ++task) {
            auto& members = groups[task];
            const auto& link = links[task];
            if (!remaining || members.size() == 1 || link.producers.empty() || link.before.empty()) {
                next.push_back(std::move(members));
                continue;
            }
            std::pair<std::size_t, std::size_t> score{};
            for (auto before : link.before) {
                std::size_t delayed = 0;
                for (auto member : members) {
                    late[member] = std::ranges::any_of(inputs[member], [&](auto edge) {
                        const auto source = owner[edge.source];
                        return source == before || (source == task && late[edge.source]);
                    });
                    delayed += late[member];
                }
                if (delayed == members.size()) continue;
                const std::size_t freed = std::ranges::count_if(link.producers, [&](const Ids& producers) {
                    return std::ranges::none_of(producers, [&](auto producer) { return late[producer]; });
                });
                const auto candidate = std::pair{freed, std::min(delayed, members.size() - delayed)};
                if (freed && candidate > score) {
                    score = candidate;
                    for (auto member : members) best[member] = late[member];
                }
            }
            if (!score.first) {
                next.push_back(std::move(members));
                continue;
            }
            Ids ready, waiting;
            for (auto member : members) (best[member] ? waiting : ready).push_back(member);
            next.push_back(std::move(ready));
            next.push_back(std::move(waiting));
            --remaining;
        }
        groups.swap(next);
        if (!remoteParts.empty()) break;
        if (groups.size() == next.size()) remoteParts = parts;
    }
    if (groups.size() == dag.order.size()) return;

    std::vector<Cluster> next(costs.size());
    for (auto& members : groups) {
        const auto target = members.front();
        auto& item = next[target];
        item.part = parts[target];
        for (auto member : members) {
            owner[member] = target;
            item.cost += costs[member];
        }
        item.members = std::move(members);
    }
    for (NodeId dest = 0; dest < costs.size(); ++dest) {
        for (auto edge : inputs[dest]) {
            const auto source = owner[edge.source];
            if (source != owner[dest]) next[source].succ.push_back(owner[dest]);
        }
    }
    dag.nodes.swap(next);
    dag.rebuild();
}

void reduceBoxEdges(Dag& dag) {
    Ids rank(dag.nodes.size());
    for (NodeId index = 0; index < dag.order.size(); ++index) rank[dag.order[index]] = index;
    std::vector<Ids> rows(dag.order.size());
    for (auto id : dag.order) {
        auto& node = dag.nodes[id];
        for (auto pred : node.pred) rows[rank[id]].push_back(rank[pred]);
        node.pred.clear();
        node.succ.clear();
    }
    reducePredecessors(rows);
    for (NodeId index = 0; index < rows.size(); ++index)
        for (auto pred : rows[index])
            dag.nodes[dag.order[pred]].succ.push_back(dag.order[index]);
    dag.rebuild();
}

void restoreTaskEdges(const Graph& graph, const Schedule& schedule, Dag& dag) {
    Ids owner(dag.nodes.size());
    for (auto id : dag.order) {
        auto& node = dag.nodes[id];
        for (auto member : node.members) owner[member] = id;
        node.pred.clear();
        node.succ.clear();
    }
    visitEdges(graph, schedule, [](NodeId) { return true; }, [&](NodeId source, NodeId dest, std::size_t, bool) {
        if (owner[source] != owner[dest]) dag.nodes[owner[source]].succ.push_back(owner[dest]);
    });
    dag.rebuild();
}

void packShortTasks(const Graph& graph, const Schedule& schedule, Dag& dag, uint64_t total) {
    const auto target = 32 * schedule.simThreads;
    if (schedule.cacheGroups != 2 || dag.nodes.size() <= 16 * target ||
        dag.order.size() <= target || dag.order.size() > 4 * target)
        return;

    const auto limit = total / dag.order.size();
    const auto& nodes = dag.nodes;
    reduceBoxEdges(dag);
    Ids height(nodes.size());
    for (auto iter = dag.order.rbegin(); iter != dag.order.rend(); ++iter)
        for (auto next : nodes[*iter].succ)
            height[*iter] = std::max(height[*iter], height[next] + 1);

    std::map<std::tuple<std::size_t, std::size_t, NodeId>, Ids> rows;
    for (auto id : dag.order) {
        const auto& node = nodes[id];
        if (node.cost <= limit / 4)
            rows[{node.part, node.level, height[id]}].push_back(id);
    }
    contract(dag, target, limit, UINT64_MAX / 4, [&](auto join) {
        std::vector<bool> taken(nodes.size()), marked(nodes.size());
        Ids parents;
        auto include = [&](NodeId id) {
            taken[id] = true;
            for (auto parent : nodes[id].pred) {
                if (marked[parent]) continue;
                marked[parent] = true;
                parents.push_back(parent);
            }
        };
        for (auto& [key, row] : rows) {
            std::ranges::stable_sort(row, {}, [&](auto id) {
                return std::pair{nodes[id].distTop, nodes[id].pred.size()};
            });
            for (auto base : row) {
                if (taken[base]) continue;
                const auto& block = nodes[base];
                include(base);
                for (unsigned count = 1; count < 8; ++count) {
                    auto choice = noNode;
                    std::tuple<std::ptrdiff_t, std::size_t, uint64_t> best{};
                    for (auto id : row) {
                        const auto& node = nodes[id];
                        if (taken[id] || node.cost + block.cost > limit) continue;
                        const auto common = std::ranges::count_if(node.pred, [&](auto parent) { return marked[parent]; });
                        const auto [early, late] = std::minmax(node.distTop, block.distTop);
                        const auto score = std::tuple{-common, node.pred.size() - common, late - early};
                        if (choice == noNode || score < best) {
                            choice = id;
                            best = score;
                        }
                    }
                    if (choice == noNode || !join(choice, base)) break;
                    include(choice);
                }
                for (auto parent : parents) marked[parent] = false;
                parents.clear();
            }
        }
    });
    for (auto id : dag.order) std::ranges::sort(dag.nodes[id].members);
    restoreTaskEdges(graph, schedule, dag);
}

void coarsen(const Graph& graph, Dag& dag, const Schedule& schedule, uint64_t total, bool clustered) {
    const auto target = 32 * schedule.simThreads;
    const bool large = dag.order.size() > 16 * target;
    // On a multi-cluster graph keep each cache group together through
    // contraction. A coarser cap trades a few local choices for fewer waits.
    const auto buckets = std::clamp(dag.order.size() / 16, target / 2, clustered ? target * 3 / 4 : target * 3 / 2);
    const auto cap = std::max<uint64_t>(1, total / buckets);
    uint64_t rawCP = 0;
    for (auto u : dag.order)
        rawCP = std::max(rawCP, dag.nodes[u].distTop + dag.nodes[u].cost + dag.nodes[u].distTail);
    const auto cpCap = large
        ? std::max(clustered ? rawCP * 3 / 2 : rawCP * 2, total / std::max<uint64_t>(1, 7 * (schedule.simThreads - 1) / 2))
        : UINT64_MAX / 4;
    const auto& nodes = dag.nodes;
    place(dag, clustered ? schedule.cacheGroups : schedule.simThreads, total);
    const bool reduce = large && schedule.cacheGroups == 2;
    if (reduce) reduceBoxEdges(dag);
    // A whole connected component in a two-level band is convex. Excluded
    // hubs can only be sources or sinks within that band, so cannot relay
    // between two components. Never contract a partial component.
    const auto pack = [&](std::size_t parity) {
        contract(dag, target, cap, cpCap, [&](auto join) {
            constexpr std::size_t maxDegree = 256;
            std::vector<bool> seen(nodes.size());
            Ids group;
            auto remaining = dag.order.size() - target;
            const auto neighbors = [&](NodeId u) -> const Ids& {
                return nodes[u].level % 2 == parity ? nodes[u].succ : nodes[u].pred;
            };
            for (auto u : dag.order) {
                if (seen[u] || neighbors(u).size() > maxDegree) continue;
                group.assign(1, u);
                seen[u] = true;
                uint64_t weight = 0, gTop = 0, gTail = 0;
                std::size_t towardBand = 0, awayFromBand = 0;
                for (std::size_t i = 0; i < group.size(); ++i) {
                    const auto v = group[i];
                    if (clustered) {
                        towardBand += neighbors(v).size();
                        awayFromBand += nodes[v].pred.size() + nodes[v].succ.size() - neighbors(v).size();
                    }
                    weight += nodes[v].cost;
                    gTop = std::max(gTop, nodes[v].distTop);
                    gTail = std::max(gTail, nodes[v].distTail);
                    for (auto w : neighbors(v)) {
                        if (seen[w] || neighbors(w).size() > maxDegree) continue;
                        const auto [low, high] = std::minmax(nodes[v].level, nodes[w].level);
                        if (low + 1 != high) continue;
                        seen[w] = true;
                        group.push_back(w);
                    }
                }
                if (awayFromBand > towardBand || group.size() <= 1 || weight > cap || gTop + weight + gTail > cpCap ||
                    group.size() - 1 > remaining)
                    continue;
                remaining -= group.size() - 1;
                for (std::size_t i = 1; i < group.size(); ++i) join(group[i], u);
            }
        });
    };
    const auto stitch = [&](std::size_t parity = 0, bool keepSides = false) {
        contract(dag, target, cap, cpCap, [&](auto join) {
            // Within each disjoint level pair, contract into the last parent
            // in descending (fanout, id) order. Every other edge between
            // contracted groups goes strictly forward in that same order.
            for (auto v : dag.order) {
                if (nodes[v].level % 2 == parity)
                    continue;
                NodeId parent = noNode;
                for (auto u : nodes[v].pred) {
                    if (nodes[u].level + 1 != nodes[v].level)
                        continue;
                    if (parent == noNode) {
                        parent = u;
                        continue;
                    }
                    if (nodes[parent].part != nodes[v].part || nodes[u].part != nodes[v].part ||
                        nodes[parent].succ.size() > 8 || nodes[u].succ.size() > 8) {
                        parent = noNode;
                        break;
                    }
                    if (std::pair{nodes[u].succ.size(), u} < std::pair{nodes[parent].succ.size(), parent})
                        parent = u;
                }
                if (parent != noNode && (!keepSides || nodes[parent].part == nodes[v].part))
                    join(v, parent);
            }
        });
    };
    for (bool sameEvent : {true, false}) {
        for (bool forward : {false, true}) {
            contract(dag, target, cap, cpCap, [&](auto join) {
                for (std::size_t i = 0; i < dag.order.size(); ++i) {
                    const auto u = dag.order[forward ? i : dag.order.size() - i - 1];
                    const auto& neighbors = forward ? nodes[u].pred : nodes[u].succ;
                    if (neighbors.size() != 1)
                        continue;
                    const auto v = neighbors.front();
                    if (!sameEvent || schedule.nodes[u].snEvent == schedule.nodes[v].snEvent)
                        join(u, v);
                }
            });
        }
        pack(0);
        pack(1);
        stitch();
    }
    contract(dag, target, cap, cpCap, [&](auto join) {
        using Signature = std::pair<Ids, Ids>;
        std::unordered_map<Signature, NodeId, slang::hash<Signature>> siblings;
        for (auto u : dag.order) {
            auto [it, fresh] = siblings.try_emplace(Signature{nodes[u].pred, nodes[u].succ}, u);
            if (!fresh && !join(u, it->second))
                it->second = u;
        }
    });
    stitch(1);
    // Cut before packing independent nodes into level buckets. A bucket
    // spanning both sides would force a permanent remote reader or writer.
    if (clustered && schedule.cacheGroups == 2) cacheBisection(schedule, dag, total, large);
    // Equal-level buckets preserve strict level increase along every edge.
    contract(dag, target, cap, UINT64_MAX / 4, [&](auto join) {
        Ids sorted = dag.order;
        // Separate critical consumers from terminal work at the same depth.
        Ids height(nodes.size());
        for (auto it = dag.order.rbegin(); it != dag.order.rend(); ++it)
            for (auto v : nodes[*it].succ)
                height[*it] = std::max(height[*it], height[v] + 1);
        std::vector<uint64_t> levelCap(nodes[sorted.back()].level + 1);
        std::vector<std::size_t> width(levelCap.size());
        for (auto u : sorted) {
            ++width[nodes[u].level];
            levelCap[nodes[u].level] += nodes[u].cost;
        }
        for (auto& cost : levelCap)
            cost = std::min(cap, std::max<uint64_t>(64, cost / (2 * schedule.simThreads)));
        const auto isHotSpan = [&](NodeId u) {
            return large && nodes[u].distTop + nodes[u].cost + nodes[u].distTail >= cpCap * 3 / 4;
        };
        std::ranges::sort(sorted, {}, [&](auto u) {
            return std::tuple{nodes[u].level, nodes[u].part, isHotSpan(u), height[u], u};
        });
        auto bucket = sorted.front();
        bool bucketHot = isHotSpan(bucket);
        std::size_t count = 0;
        for (auto u : sorted) {
            const auto level = nodes[u].level;
            const bool uHot = isHotSpan(u);
            const auto effCap = uHot ? std::max<uint64_t>(64, levelCap[level] / 4) : levelCap[level];
            // The cost floor can otherwise swallow a whole level of tiny boxes.
            const bool full = levelCap[level] == 64 && count * (2 * schedule.simThreads) >= width[level];
            if (nodes[bucket].level != level || nodes[bucket].part != nodes[u].part || bucketHot != uHot ||
                full || !count || nodes[bucket].cost + nodes[u].cost > effCap || !join(u, bucket)) {
                bucket = u;
                bucketHot = uHot;
                count = 0;
            }
            ++count;
        }
    });
    stitch(0, clustered);
    if (reduce) restoreTaskEdges(graph, schedule, dag);
}

// A net is a published value or a state, counted once per neighboring
// task. Bisect the contracted graph before assigning lanes. Both fanout
// and reader/writer multiplicity would bias an ordinary edge cut.
struct CacheNet {
    unsigned pins[2]{};

    int64_t gain(unsigned side, int64_t count) const {
        const int64_t from = pins[side], to = pins[1 - side];
        return 128 * (int(from == count) - int(to == 0)) + 128 * count * (to - from + count) / (from + to);
    }
};

using CachePair = std::pair<NodeId, NodeId>;
using Couplings = std::unordered_map<CachePair, uint64_t, slang::hash<CachePair>>;

void refineCacheGroups(const Dag& dag, const Couplings& coupled, const std::vector<Ids>& incident,
                       std::vector<CacheNet>& nets, std::vector<uint8_t>& side,
                       uint64_t (&load)[2], uint64_t total) {
    struct Branch {
        NodeId left = noNode, right = noNode;
        uint64_t cost = 0;
        unsigned height = 0;
    };
    const auto leaves = side.size();
    std::vector<Branch> tree(leaves);
    Ids parent(leaves);
    for (auto id : dag.order) {
        tree[id].cost = dag.nodes[id].cost;
        parent[id] = id;
    }
    const auto root = [&](NodeId id) {
        while (id != parent[id]) id = parent[id];
        return id;
    };
    std::vector<std::tuple<uint64_t, NodeId, NodeId>> edges;
    for (const auto& [pair, weight] : coupled)
        if (side[pair.first] == side[pair.second]) edges.emplace_back(weight, pair.first, pair.second);
    std::ranges::sort(edges, std::greater{});
    const auto slack = total / 32;
    for (const auto& [weight, first, second] : edges) {
        const auto left = root(first), right = root(second);
        if (left == right) continue;
        const auto cost = tree[left].cost + tree[right].cost;
        const auto height = 1 + std::max(tree[left].height, tree[right].height);
        if (cost > slack || height > 24) continue;
        const auto id = tree.size();
        tree.push_back({left, right, cost, height});
        parent[left] = parent[right] = id;
        parent.push_back(id);
        side.push_back(side[left]);
    }
    Ids counts(nets.size()), indices, pending;
    for (auto group = tree.size(); group-- > leaves;) {
        const auto old = side[group], next = static_cast<uint8_t>(1 - old);
        const auto& block = tree[group];
        side[block.left] = side[block.right] = old;
        if (load[next] + block.cost > total / 2 + slack) continue;
        pending.push_back(group);
        indices.clear();
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            if (id >= leaves) {
                pending.push_back(tree[id].left);
                pending.push_back(tree[id].right);
                continue;
            }
            for (auto index : incident[id])
                if (!counts[index]++) indices.push_back(index);
        }
        int64_t gain = 0;
        for (auto index : indices) gain += nets[index].gain(old, counts[index]);
        if (gain > 0) {
            for (auto index : indices) {
                nets[index].pins[old] -= counts[index];
                nets[index].pins[next] += counts[index];
            }
            load[old] -= block.cost;
            load[next] += block.cost;
            side[block.left] = side[block.right] = next;
        }
        for (auto index : indices) counts[index] = 0;
    }
    side.resize(leaves);
}

void cacheBisection(const Schedule& schedule, Dag& dag, uint64_t total, bool refine) {
    Ids owner(dag.nodes.size());
    for (auto u : dag.order)
        for (auto member : dag.nodes[u].members)
            owner[member] = u;
    Ids order = dag.order;
    std::ranges::stable_sort(order, {}, [&](auto id) { return dag.nodes[id].part; });
    std::vector<uint8_t> side(owner.size());
    uint64_t load[2]{};
    for (auto id : order) {
        side[id] = load[0] >= total / 2;
        load[side[id]] += dag.nodes[id].cost;
    }
    std::vector<CacheNet> nets;
    Couplings coupled;
    std::vector<Ids> incident(owner.size());
    Ids pins;
    const auto add = [&] {
        std::ranges::sort(pins);
        pins.erase(std::unique(pins.begin(), pins.end()), pins.end());
        if (pins.size() > 1) {
            if (refine && pins.size() <= 8) {
                for (auto left : pins)
                    for (auto right : pins)
                        if (left < right) coupled[{left, right}] += 256 / (pins.size() - 1);
            }
            auto& net = nets.emplace_back();
            for (auto id : pins) {
                ++net.pins[side[id]];
                incident[id].push_back(nets.size() - 1);
            }
        }
        pins.clear();
    };
    for (const auto& row : schedule.boundaries) {
        if (row.producer != noNode) pins.push_back(owner[row.producer]);
        for (auto v : row.consumers) pins.push_back(owner[v]);
        add();
    }
    for (const auto& state : schedule.states) {
        for (auto u : state.readers) pins.push_back(owner[u]);
        for (auto v : state.writers) pins.push_back(owner[v]);
        add();
    }
    const auto limit = total / 2 + total / 32;
    for (unsigned sweep = 0; sweep < 12; ++sweep) {
        bool changed = false;
        std::ranges::reverse(order);
        for (auto id : order) {
            const auto old = side[id], next = static_cast<uint8_t>(1 - old);
            const auto cost = dag.nodes[id].cost;
            if (load[next] + cost > limit) continue;
            int64_t gain = 0;
            for (auto index : incident[id]) {
                const auto& net = nets[index];
                // Net elimination plus a normalized pairwise gain for
                // moving one more pin of an already split high-fanout net.
                gain += net.gain(old, 1);
            }
            if (gain <= 0) continue;
            for (auto index : incident[id]) {
                --nets[index].pins[old];
                ++nets[index].pins[next];
            }
            load[old] -= cost;
            load[next] += cost;
            side[id] = next;
            changed = true;
        }
        if (!changed) break;
    }
    if (refine) refineCacheGroups(dag, coupled, incident, nets, side, load, total);
    for (auto id : order) dag.nodes[id].part = side[id];
}

} // namespace

std::vector<Ids> projectMTaskPredecessors(const core::Graph& graph, const Schedule& schedule,
                                         const std::vector<bool>& keep, std::optional<std::size_t> inactiveReader) {
    const auto& plan = *schedule.mtasks;
    Ids owner(schedule.nodes.size(), noNode);
    for (const auto& task : plan.tasks) {
        if (!keep.at(task.id)) continue;
        for (auto u : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            owner[u] = task.id;
    }
    std::vector<Ids> pred(plan.tasks.size());
    visitEdges(graph, schedule, [&](NodeId u) { return owner.at(u) != noNode; },
               [&](NodeId u, NodeId v, std::size_t, bool war) {
                   if (war && inactiveReader == u) return;
                   const auto a = owner[u], b = owner[v];
                   if (a != b) pred[b].push_back(a);
               });
    reducePredecessors(pred);
    return pred;
}

void MTaskOrder::include(const std::vector<std::vector<std::size_t>>& predecessors,
                         const std::vector<bool>& keep) {
    const auto count = keep.size();
    if (predecessors.size() != count)
        throw std::invalid_argument("MTask projection size mismatch");
    if (rows_.empty()) {
        words_ = (count + 63) / 64;
        rows_.assign(count * words_, UINT64_MAX);
    }
    if (rows_.size() != count * words_)
        throw std::invalid_argument("MTask order size mismatch");
    std::vector<uint64_t> reach(rows_.size()), present(words_);
    for (std::size_t t = 0; t < count; ++t) {
        if (!keep[t]) continue;
        present[t / 64] |= uint64_t{1} << (t % 64);
        auto* row = reach.data() + t * words_;
        row[t / 64] |= uint64_t{1} << (t % 64);
        for (auto p : predecessors[t]) {
            if (p >= t || !keep[p])
                throw std::invalid_argument("Invalid MTask predecessor");
            const auto* src = reach.data() + p * words_;
            for (std::size_t w = 0; w < words_; ++w) row[w] |= src[w];
        }
        // Later tasks cannot be predecessors. Only the lower triangle is queried.
        for (std::size_t w = 0; w <= t / 64; ++w)
            rows_[t * words_ + w] &= row[w] | ~present[w];
    }
}

bool MTaskOrder::ordered(std::size_t a, std::size_t b) const {
    if (a > b) std::swap(a, b);
    return (rows_.at(b * words_ + a / 64) >> (a % 64)) & 1;
}

void planMTasks(const Graph& graph, Schedule& schedule) {
    if (!schedule.cacheGroups || schedule.simThreads % schedule.cacheGroups)
        throw std::invalid_argument("Cache groups must divide simulation threads");
    if (schedule.simThreads == 1)
        return;
    const auto threads = schedule.simThreads;
    const auto cores = threads / schedule.cacheGroups;
    if (!threads || threads > 256 || schedule.partitionMode != PartitionMode::EventTwoLayer)
        throw std::invalid_argument("MTasks require event-two-layer and 2..256 simulation threads");
    if (schedule.compute.size() != schedule.nodes.size())
        throw std::invalid_argument("Incomplete Compute order in MTask input");
    MTaskSchedule plan{.simThreads = threads};
    auto dag = supernodes(graph, schedule, plan);
    const auto& nodes = dag.nodes;
    const auto n = nodes.size();
    const bool clustered = schedule.cacheGroups > 1;
    if (dag.order.size() > 32 * threads) {
        std::vector<uint64_t> costs;
        if (clustered) {
            costs.reserve(n);
            for (const auto& node : nodes) costs.push_back(node.cost);
        }
        coarsen(graph, dag, schedule, plan.totalCost, clustered);
        // P-34 numbers boxes in topological order. Restrict that order to
        // each cluster, preserving its activity and event locality.
        for (auto u : dag.order)
            std::ranges::sort(dag.nodes[u].members);
        if (clustered) splitWideTasks(graph, schedule, dag, costs, plan.totalCost);
        if (clustered) splitDependentTasks(graph, schedule, dag, costs);
        packShortTasks(graph, schedule, dag, plan.totalCost);
    }

    std::vector<uint64_t> bottom(n), finish(n), available(threads), work(threads);
    Ids remaining(n), assigned(n);
    std::priority_queue<std::pair<uint64_t, NodeId>> ready;
    for (auto it = dag.order.rbegin(); it != dag.order.rend(); ++it) {
        const auto u = *it;
        for (auto v : nodes[u].succ)
            bottom[u] = std::max(bottom[u], bottom[v]);
        bottom[u] += nodes[u].cost;
        plan.criticalPathCost = std::max(plan.criticalPathCost, bottom[u]);
        plan.dagEdges += nodes[u].pred.size();
        remaining[u] = nodes[u].pred.size();
        if (!remaining[u])
            ready.emplace(bottom[u], u);
    }
    const auto comm = std::max<uint64_t>(1, plan.totalCost / std::max<std::size_t>(1, dag.order.size()) / 8);
    using Progress = std::vector<uint32_t>;
    std::vector<Progress> known(threads, Progress(threads)), published;
    plan.tasks.reserve(dag.order.size());
    Ids groups, wave(n), last(threads);
    groups.reserve(dag.order.size());
    Ids owner(n);
    for (auto u : dag.order)
        for (auto member : nodes[u].members)
            owner[member] = u;
    const auto remote = [&](std::size_t a, std::size_t b) {
        return clustered && a / cores != b / cores;
    };
    std::vector<uint64_t> local(threads);
    while (!ready.empty()) {
        const auto u = ready.top().second;
        ready.pop();
        const auto& group = nodes[u];
        auto& task = plan.tasks.emplace_back();
        task.id = static_cast<uint32_t>(plan.tasks.size() - 1);
        assigned[u] = task.id;
        task.cost = group.cost;
        // Charge transfers even when arrival is hidden by earlier work.
        std::ranges::fill(local, 0);
        uint64_t weight = 0;
        for (auto member : group.members) {
            for (auto source : dag.incoming[member]) {
                const auto pred = owner[source];
                if (pred == u) continue;
                ++local[plan.tasks[assigned[pred]].thread];
                ++weight;
            }
        }
        // Later predecessors can imply earlier ones. Inherit only what was
        // published at that exact step, never the producer's current progress.
        Ids predecessors;
        for (auto p : group.pred)
            predecessors.push_back(assigned[p]);
        std::ranges::sort(predecessors, std::greater{});
        Progress selected, progress;
        std::vector<MTaskWait> waits;
        uint64_t best = UINT64_MAX;
        for (uint32_t t = 0; t < threads; ++t) {
            auto start = available[t];
            for (auto p : group.pred) {
                const auto from = plan.tasks[assigned[p]].thread;
                start = std::max(start, finish[p] + (from == t ? 0 : remote(from, t) ? 3 * comm : comm));
            }
            const auto refill = std::min((weight - local[t]) * std::min<std::size_t>(8, threads), group.cost / 2);
            const auto home = n <= 32 * threads || clustered || group.part == t ? 0 : std::min(group.cost, comm);
            progress = known[t];
            waits.clear();
            for (auto id : predecessors) {
                const auto& pred = plan.tasks[id];
                if (progress[pred.thread] >= pred.step)
                    continue;
                waits.push_back({pred.thread, pred.step});
                for (std::size_t i = 0; i < threads; ++i)
                    progress[i] = std::max(progress[i], published[id][i]);
            }
            const auto migrate = clustered && n > 32 * threads && group.part != t / cores
                ? 256 * comm + group.cost : 0;
            const auto remoteWaits = clustered ? std::ranges::count_if(waits, [&](const auto& wait) {
                return remote(wait.thread, t);
            }) : 0;
            const auto score = start + refill + home + comm * (waits.size() + 4 * remoteWaits) + migrate;
            if (score < best) {
                selected = progress;
                task.waits = waits;
                task.thread = t;
                best = score;
                finish[u] = start + refill + task.cost;
            }
        }
        const auto t = task.thread;
        available[t] = finish[u];
        work[t] += task.cost;
        task.step = ++selected[t];
        known[t] = selected;
        published.push_back(std::move(selected));
        plan.crossThreadWaits += task.waits.size();

        // Lexicographic (wave, thread, step) is topological. Only a
        // dependency from a higher thread id forces a new wave.
        auto& rank = last[t];
        for (auto pred : group.pred)
            rank = std::max(rank, wave[pred] + (plan.tasks[assigned[pred]].thread > t));
        wave[u] = rank;
        groups.push_back(u);
        for (auto v : group.succ)
            if (!--remaining[v])
                ready.emplace(bottom[v], v);
    }
    // Preserve the per-thread order and all published step numbers.
    std::ranges::stable_sort(groups, {}, [&](auto u) {
        return std::pair{wave[u], plan.tasks[assigned[u]].thread};
    });
    auto tasks = std::move(plan.tasks);
    plan.tasks.clear();
    plan.tasks.reserve(groups.size());
    Ids compute;
    compute.reserve(n);
    for (auto u : groups) {
        auto& task = plan.tasks.emplace_back(std::move(tasks[assigned[u]]));
        task.id = static_cast<uint32_t>(plan.tasks.size() - 1);
        task.slotBegin = compute.size();
        task.slotCount = nodes[u].members.size();
        for (auto member : nodes[u].members) {
            compute.push_back(member);
            task.hasTop |= schedule.nodes[member].snEvent->kind == EventKind::Top;
        }
    }
    plan.maxThreadCost = std::ranges::max(work);
    schedule.compute = std::move(compute);
    schedule.mtasks = std::move(plan);
}

} // namespace wolvrix::lib::transform::partition
