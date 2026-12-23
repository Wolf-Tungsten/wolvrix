#include "transform/grhsim-partition/mtask.hpp"

#include "core/op_definition.hpp"
#include "effect-census.hpp"
#include "slang/util/Hash.h"
#include "transform/grhsim-guide/size.hpp"

#include <algorithm>
#include <bit>
#include <numeric>
#include <queue>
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
            if (keep(v)) add(row.producer, v, row.consumers.size());
    }
    for (const auto& state : schedule.states) {
        for (auto reader : state.readers) {
            if (!keep(reader)) continue;
            for (auto writer : state.writers)
                if (keep(writer)) add(reader, writer, state.readers.size() * state.writers.size());
        }
        NodeId previous = noNode;
        for (auto writer : state.writers) {
            if (!keep(writer)) continue;
            if (previous != noNode) add(previous, writer, 1);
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
        if (previous != noNode) add(previous, it->second, 1);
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
    const auto add = [&](NodeId u, NodeId v, std::size_t fanout = 1) {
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


void coarsen(Dag& dag, const Schedule& schedule, uint64_t total) {
    const auto target = 32 * schedule.simThreads;
    const bool large = dag.order.size() > 16 * target;
    // Limit refinement on graphs with few boxes.
    const auto buckets = std::clamp(dag.order.size() / 16, target / 2, target * 3 / 2);
    const auto cap = std::max<uint64_t>(1, total / buckets);
    uint64_t rawCP = 0;
    for (auto u : dag.order)
        rawCP = std::max(rawCP, dag.nodes[u].distTop + dag.nodes[u].cost + dag.nodes[u].distTail);
    const auto cpCap = large
        ? std::max(rawCP * 2, total / std::max<uint64_t>(1, 7 * (schedule.simThreads - 1) / 2))
        : UINT64_MAX / 4;
    const auto& nodes = dag.nodes;
    place(dag, schedule.simThreads, total);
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
                for (std::size_t i = 0; i < group.size(); ++i) {
                    const auto v = group[i];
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
                if (group.size() <= 1 || weight > cap || gTop + weight + gTail > cpCap ||
                    group.size() - 1 > remaining)
                    continue;
                remaining -= group.size() - 1;
                for (std::size_t i = 1; i < group.size(); ++i) join(group[i], u);
            }
        });
    };
    const auto stitch = [&](std::size_t parity = 0) {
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
                if (parent != noNode)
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
    stitch();
}

} // namespace

std::vector<Ids> projectMTaskPredecessors(const core::Graph& graph, const Schedule& schedule,
                                         const std::vector<bool>& keep) {
    const auto& plan = *schedule.mtasks;
    Ids owner(schedule.nodes.size(), noNode);
    for (const auto& task : plan.tasks) {
        if (!keep.at(task.id)) continue;
        for (auto u : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            owner[u] = task.id;
    }
    std::vector<Ids> pred(plan.tasks.size());
    visitEdges(graph, schedule, [&](NodeId u) { return owner.at(u) != noNode; },
               [&](NodeId u, NodeId v, std::size_t) {
                   const auto a = owner[u], b = owner[v];
                   if (a != b) pred[b].push_back(a);
               });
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
    if (schedule.simThreads == 1)
        return;
    const auto threads = schedule.simThreads;
    if (!threads || threads > 256 || schedule.partitionMode != PartitionMode::EventTwoLayer)
        throw std::invalid_argument("MTasks require event-two-layer and 2..256 simulation threads");
    if (schedule.compute.size() != schedule.nodes.size())
        throw std::invalid_argument("Incomplete Compute order in MTask input");
    MTaskSchedule plan{.simThreads = threads};
    auto dag = supernodes(graph, schedule, plan);
    const auto& nodes = dag.nodes;
    const auto n = nodes.size();
    if (dag.order.size() > 32 * threads) {
        coarsen(dag, schedule, plan.totalCost);
        // P-34 numbers boxes in topological order. Restrict that order to
        // each cluster, preserving its activity and event locality.
        for (auto u : dag.order)
            std::ranges::sort(dag.nodes[u].members);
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
            for (auto p : group.pred)
                start = std::max(start, finish[p] + (plan.tasks[assigned[p]].thread == t ? 0 : comm));
            const auto refill = std::min((weight - local[t]) * std::min<std::size_t>(8, threads), group.cost / 2);
            const auto home = n <= 32 * threads || group.part == t ? 0 : std::min(group.cost, comm);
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
            const auto score = start + refill + home + comm * waits.size();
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
