#include "transform/grhsim-partition/mtask.hpp"

#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "effect-census.hpp"
#include "slang/util/Hash.h"
#include "transform/grhsim-cost/contract.hpp"
#include "transform/grhsim-guide/hot-classification.hpp"
#include "transform/grhsim-guide/model.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/commit-plan.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/mode-order.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/grhsim-partition/scenario-balance.hpp"
#include "transform/grhsim-partition/war-policy.hpp"

#if WOLVRIX_HAVE_MT_KAHYPAR
#include <mtkahypar.h>
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <queue>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {

namespace {
std::atomic<int> gMTaskHierOverride{-1};
std::atomic<int> gSelectiveNbaModeOverride{-1};
std::atomic<int> gSelectiveNbaMaxXcOverride{-1};
std::atomic<int> gSelectiveNbaWarCapOverride{-1};
std::atomic<int> gSelectiveNbaBudgetOverride{-1};
std::atomic<int> gMTaskTargetTasksOverride{-1};
std::atomic<int> gMTaskKm1RoundsOverride{-1};

// Wave 11 (P11C-2): Cached #GrhWarmStartScenarios01 loader for lower-level stochastic augmented-DAG lane refinement.
struct IslandScenarioTable {
    std::size_t numIslands = 0;
    std::size_t numScenarios = 0;
    std::vector<double> scenProb;
    std::vector<uint8_t> scenWl;
    std::vector<double> scenIslSum; // [isl * K + k]
    std::unordered_map<std::string, std::vector<float>> stateTicks;
};

std::shared_ptr<const IslandScenarioTable> loadIslandScenarioTable(const char* path) {
    if (!path || path[0] == '\0') return nullptr;
    static std::mutex cacheMu;
    static std::unordered_map<std::string, std::shared_ptr<const IslandScenarioTable>> cache;
    const std::string key(path);
    {
        std::lock_guard<std::mutex> lk(cacheMu);
        if (const auto it = cache.find(key); it != cache.end())
            return it->second;
    }
    std::ifstream sf(path);
    if (!sf) return nullptr;
    auto tbl = std::make_shared<IslandScenarioTable>();
    std::vector<double> valsBuf;
    std::string line;
    auto ensureScen = [&](std::size_t kNeed, std::size_t nIsl) {
        if (tbl->numIslands == 0 && nIsl > 0) tbl->numIslands = nIsl;
        if (tbl->numScenarios >= kNeed) return;
        const std::size_t oldK = tbl->numScenarios;
        tbl->numScenarios = kNeed;
        tbl->scenProb.resize(kNeed, 0.0);
        tbl->scenWl.resize(kNeed, 0u);
        if (tbl->numIslands > 0) {
            std::vector<double> nextSum(tbl->numIslands * kNeed, 0.0);
            for (std::size_t c = 0; c < tbl->numIslands; ++c)
                for (std::size_t k = 0; k < oldK; ++k)
                    if (c * oldK + k < tbl->scenIslSum.size())
                        nextSum[c * kNeed + k] = tbl->scenIslSum[c * oldK + k];
            tbl->scenIslSum.swap(nextSum);
        }
    };
    while (std::getline(sf, line)) {
        if (line.empty()) continue;
        if (line[0] == '#') {
            std::istringstream hs(line);
            std::string tag;
            uint64_t val = 0;
            if (hs >> tag >> val) {
                if (tag == "#islands" && val > 0 && val <= 64) tbl->numIslands = static_cast<std::size_t>(val);
                else if (tag == "#scenarios" && val > 0 && val <= 4096) ensureScen(static_cast<std::size_t>(val), tbl->numIslands);
            }
            continue;
        }
        if (line.size() >= 2 && (line[0] == 'W' || line[0] == 'R') && (line[1] == '\t' || line[1] == ' ')) {
            std::istringstream ls(line.substr(2));
            std::size_t k = 0;
            uint32_t wl = 0;
            double prob = 0.0;
            if (!(ls >> k >> wl >> prob) || k >= 4096) continue;
            const std::size_t nIsl = tbl->numIslands ? tbl->numIslands : 8u;
            ensureScen(k + 1, nIsl);
            tbl->scenProb[k] = std::max(0.0, prob);
            tbl->scenWl[k] = static_cast<uint8_t>(std::min<uint32_t>(wl, 2u));
            double dummy = 0.0;
            for (std::size_t c = 0; c < nIsl; ++c) ls >> dummy; // skip p1
            for (std::size_t c = 0; c < nIsl; ++c) {
                double s = 0.0;
                if (ls >> s) tbl->scenIslSum[c * tbl->numScenarios + k] = std::max(0.0, s);
            }
        } else if (line.size() >= 2 && line[0] == 'S' && (line[1] == '\t' || line[1] == ' ')) {
            if (tbl->numScenarios == 0) continue;
            const auto tab1 = line.find('\t', 2);
            if (tab1 == std::string::npos) continue;
            std::string sym = line.substr(2, tab1 - 2);
            valsBuf.clear();
            const char* cur = line.c_str() + tab1 + 1;
            const char* endPtr = line.c_str() + line.size();
            while (cur < endPtr) {
                while (cur < endPtr && (*cur == '\t' || *cur == ' ' || *cur == '\r')) ++cur;
                if (cur >= endPtr) break;
                char* next = nullptr;
                const double v = std::strtod(cur, &next);
                if (next == cur) break;
                valsBuf.push_back(v);
                cur = next;
            }
            const std::size_t nS = tbl->numScenarios;
            std::size_t off = 0;
            if (valsBuf.size() == nS + 1) off = 1;
            else if (valsBuf.size() < nS) continue;
            auto& vec = tbl->stateTicks[std::move(sym)];
            if (vec.empty()) vec.assign(nS, 0.0f);
            for (std::size_t k = 0; k < nS; ++k)
                vec[k] += static_cast<float>(std::max(0.0, valsBuf[off + k]));
        }
    }
    if (tbl->numScenarios == 0) return nullptr;
    double pSum = 0.0;
    for (double pr : tbl->scenProb) pSum += pr;
    if (pSum > 1e-12) {
        for (double& pr : tbl->scenProb) pr /= pSum;
    } else {
        std::ranges::fill(tbl->scenProb, 1.0 / double(tbl->numScenarios));
    }
    std::shared_ptr<const IslandScenarioTable> res = std::move(tbl);
    {
        std::lock_guard<std::mutex> lk(cacheMu);
        cache.emplace(key, res);
    }
    return res;
}
} // namespace

uint64_t computeNodeCost(const core::Graph& graph, const Node& node) {
    uint64_t cost = 4;
    for (auto op : node.members)
        cost += guide::estimateEmissionSize(graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(1);
    return cost;
}

bool isImmutableConstantValue(const core::Graph& graph, core::ValueId value, bool keepDeclared) {
    if (!value)
        return false;
    const auto def = graph.valueDef(value);
    if (!def || graph.opKind(def) != dialect::grh::op::constant)
        return false;
    if (graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value))
        return false;
    for (const auto& port : graph.inoutPorts()) {
        if (port.in == value || port.out == value || port.oe == value)
            return false;
    }
    if (keepDeclared && (graph.isDeclaredSymbol(graph.operationSymbol(def)) ||
                         graph.isDeclaredSymbol(graph.valueSymbol(value))))
        return false;
    const auto type = graph.valueLogicalType(value);
    if (type.kind == core::ValueType::String)
        return true;
    return type.kind == core::ValueType::Logic && type.domain == core::LogicDomain::TwoState &&
           type.shape.empty() && type.width > 0;
}

ScopedMTaskHierOverride::ScopedMTaskHierOverride(bool enabled)
    : previous_(gMTaskHierOverride.exchange(enabled ? 1 : 0, std::memory_order_relaxed)) {}

ScopedMTaskHierOverride::~ScopedMTaskHierOverride() {
    gMTaskHierOverride.store(previous_, std::memory_order_relaxed);
}

ScopedSelectiveNbaOverride::ScopedSelectiveNbaOverride(SelectiveNbaMode mode,
                                                       std::optional<std::size_t> maxXc,
                                                       std::optional<std::size_t> warCap,
                                                       std::optional<std::size_t> budget)
    : previousMode_(gSelectiveNbaModeOverride.exchange(static_cast<int>(mode), std::memory_order_relaxed)),
      previousMaxXc_(gSelectiveNbaMaxXcOverride.exchange(maxXc ? static_cast<int>(*maxXc) : -1,
                                                        std::memory_order_relaxed)),
      previousWarCap_(gSelectiveNbaWarCapOverride.exchange(warCap ? static_cast<int>(*warCap) : -1,
                                                          std::memory_order_relaxed)),
      previousBudget_(gSelectiveNbaBudgetOverride.exchange(budget ? static_cast<int>(*budget) : -1,
                                                          std::memory_order_relaxed)) {}

ScopedSelectiveNbaOverride::~ScopedSelectiveNbaOverride() {
    gSelectiveNbaModeOverride.store(previousMode_, std::memory_order_relaxed);
    gSelectiveNbaMaxXcOverride.store(previousMaxXc_, std::memory_order_relaxed);
    gSelectiveNbaWarCapOverride.store(previousWarCap_, std::memory_order_relaxed);
    gSelectiveNbaBudgetOverride.store(previousBudget_, std::memory_order_relaxed);
}

ScopedMTaskTargetTasksOverride::ScopedMTaskTargetTasksOverride(std::size_t targetTasks)
    : previous_(gMTaskTargetTasksOverride.exchange(static_cast<int>(targetTasks), std::memory_order_relaxed)) {}

ScopedMTaskTargetTasksOverride::~ScopedMTaskTargetTasksOverride() {
    gMTaskTargetTasksOverride.store(previous_, std::memory_order_relaxed);
}

ScopedMTaskKm1RoundsOverride::ScopedMTaskKm1RoundsOverride(std::size_t rounds)
    : previous_(gMTaskKm1RoundsOverride.exchange(static_cast<int>(rounds), std::memory_order_relaxed)) {}

ScopedMTaskKm1RoundsOverride::~ScopedMTaskKm1RoundsOverride() {
    gMTaskKm1RoundsOverride.store(previous_, std::memory_order_relaxed);
}


namespace v050_single {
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

void planMTasksSingleCcd(const Graph& graph, Schedule& schedule) {
    const auto threads = schedule.simThreads;
    MTaskSchedule plan{.simThreads = threads, .placementMode = PlacementMode::LegacyFallback};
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
    std::vector<uint64_t> local(threads);
    while (!ready.empty()) {
        const auto u = ready.top().second;
        ready.pop();
        const auto& group = nodes[u];
        auto& task = plan.tasks.emplace_back();
        task.id = static_cast<uint32_t>(plan.tasks.size() - 1);
        assigned[u] = task.id;
        task.cost = group.cost;
        task.homeCcd = 0;
        task.bLevel = bottom[u];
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
                start = std::max(start, finish[p] + (from == t ? 0 : comm));
            }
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

        auto& rank = last[t];
        for (auto pred : group.pred)
            rank = std::max(rank, wave[pred] + (plan.tasks[assigned[pred]].thread > t));
        wave[u] = rank;
        groups.push_back(u);
        for (auto v : group.succ)
            if (!--remaining[v])
                ready.emplace(bottom[v], v);
    }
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
} // namespace v050_single

namespace {

// Inlined deterministic Mt-KaHyPar KM1 wrapper (zero CMakeLists.txt changes).
struct MtKaHyParRuntimeState {
    std::once_flag initOnce;
    std::mutex solveMutex;
    std::size_t activeThreads = 0;
};

MtKaHyParRuntimeState& mtKaHyParRuntimeState() noexcept {
    static MtKaHyParRuntimeState state;
    return state;
}

#if WOLVRIX_HAVE_MT_KAHYPAR
std::string takeMtKaHyParError(mt_kahypar_error_t& err) {
    std::string msg;
    if (err.msg != nullptr && err.msg_len > 0)
        msg.assign(err.msg, err.msg_len);
    if (err.msg != nullptr) {
        mt_kahypar_free_error_content(&err);
        err.msg = nullptr;
        err.msg_len = 0;
    }
    return msg;
}
#endif

bool hasMtKaHyPar() noexcept {
#if WOLVRIX_HAVE_MT_KAHYPAR
    return true;
#else
    return false;
#endif
}

std::optional<std::vector<std::uint32_t>> partitionHypergraphKm1Impl(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::size_t numBlocks,
    double imbalance,
    std::size_t seed,
    std::size_t solverThreads,
    std::string& error) {
    error.clear();
    if (numVertices == 0)
        return std::vector<std::uint32_t>{};
    if (numBlocks <= 1)
        return std::vector<std::uint32_t>(numVertices, 0);
    if (numVertices < numBlocks || edgeWeights.empty()) {
        std::vector<std::size_t> order(numVertices);
        std::iota(order.begin(), order.end(), 0);
        std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) {
            return vertexWeights[a] > vertexWeights[b];
        });
        std::vector<std::uint64_t> load(numBlocks, 0);
        std::vector<std::uint32_t> part(numVertices, 0);
        for (auto v : order) {
            std::size_t best = 0;
            for (std::size_t b = 1; b < numBlocks; ++b)
                if (load[b] < load[best])
                    best = b;
            part[v] = static_cast<std::uint32_t>(best);
            load[best] += static_cast<std::uint64_t>(std::max<std::int32_t>(1, vertexWeights[v]));
        }
        return part;
    }
    if (hyperedgeOffsets.size() != edgeWeights.size() + 1 ||
        hyperedgeOffsets.front() != 0 ||
        hyperedgeOffsets.back() != pins.size() ||
        vertexWeights.size() != numVertices) {
        error = "Invalid hypergraph buffer dimensions";
        return std::nullopt;
    }
#if !WOLVRIX_HAVE_MT_KAHYPAR
    (void)imbalance;
    (void)seed;
    (void)solverThreads;
    error = "wolvrix was built without mt-kahypar support";
    return std::nullopt;
#else
    auto& state = mtKaHyParRuntimeState();
    std::size_t threads = solverThreads ? solverThreads : std::max<std::size_t>(1, std::thread::hardware_concurrency());
    std::call_once(state.initOnce, [&]() {
        mt_kahypar_initialize(threads, false);
        state.activeThreads = threads;
    });
    std::lock_guard<std::mutex> lock(state.solveMutex);

    mt_kahypar_context_t* context = nullptr;
    mt_kahypar_hypergraph_t hg{nullptr, NULLPTR_HYPERGRAPH};
    mt_kahypar_partitioned_hypergraph_t phg{nullptr, NULLPTR_PARTITION};
    mt_kahypar_error_t mtErr{};
    auto cleanup = [&]() {
        if (phg.partitioned_hg != nullptr) {
            mt_kahypar_free_partitioned_hypergraph(phg);
            phg = {nullptr, NULLPTR_PARTITION};
        }
        if (hg.hypergraph != nullptr) {
            mt_kahypar_free_hypergraph(hg);
            hg = {nullptr, NULLPTR_HYPERGRAPH};
        }
        if (context != nullptr) {
            mt_kahypar_free_context(context);
            context = nullptr;
        }
        if (mtErr.msg != nullptr)
            mt_kahypar_free_error_content(&mtErr);
    };

    context = mt_kahypar_context_from_preset(DETERMINISTIC);
    if (context == nullptr) {
        error = "mt_kahypar_context_from_preset(DETERMINISTIC) failed";
        cleanup();
        return std::nullopt;
    }
    mt_kahypar_set_seed(seed);
    mt_kahypar_set_partitioning_parameters(
        context,
        static_cast<mt_kahypar_partition_id_t>(numBlocks),
        imbalance,
        KM1);

    std::vector<mt_kahypar_hyperedge_id_t> apiPins(pins.size());
    for (std::size_t i = 0; i < pins.size(); ++i)
        apiPins[i] = static_cast<mt_kahypar_hyperedge_id_t>(pins[i]);

    const auto numEdges = static_cast<mt_kahypar_hyperedge_id_t>(edgeWeights.size());
    hg = mt_kahypar_create_hypergraph(
        context,
        static_cast<mt_kahypar_hypernode_id_t>(numVertices),
        numEdges,
        hyperedgeOffsets.data(),
        apiPins.empty() ? nullptr : apiPins.data(),
        edgeWeights.empty() ? nullptr : edgeWeights.data(),
        vertexWeights.data(),
        &mtErr);
    if (hg.hypergraph == nullptr) {
        error = "mt_kahypar_create_hypergraph failed: " + takeMtKaHyParError(mtErr);
        cleanup();
        return std::nullopt;
    }

    phg = mt_kahypar_partition(hg, context, &mtErr);
    if (phg.partitioned_hg == nullptr) {
        error = "mt_kahypar_partition failed: " + takeMtKaHyParError(mtErr);
        cleanup();
        return std::nullopt;
    }

    std::vector<mt_kahypar_partition_id_t> raw(numVertices, 0);
    mt_kahypar_get_partition(phg, raw.data());
    cleanup();

    // Canonicalize interchangeable block IDs by ascending minimum member vertex ID.
    std::vector<std::size_t> firstMember(numBlocks, numVertices + 1);
    std::vector<std::uint32_t> clamped(numVertices, 0);
    for (std::size_t i = 0; i < numVertices; ++i) {
        auto b = static_cast<std::int64_t>(raw[i]);
        if (b < 0) b = 0;
        if (b >= static_cast<std::int64_t>(numBlocks))
            b = static_cast<std::int64_t>(numBlocks - 1);
        const auto ub = static_cast<std::uint32_t>(b);
        clamped[i] = ub;
        if (i < firstMember[ub])
            firstMember[ub] = i;
    }
    std::vector<std::uint32_t> order(numBlocks);
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::stable_sort(order, {}, [&](std::uint32_t b) { return firstMember[b]; });
    std::vector<std::uint32_t> remap(numBlocks, 0);
    for (std::uint32_t dst = 0; dst < numBlocks; ++dst)
        remap[order[dst]] = dst;

    std::vector<std::uint32_t> result(numVertices, 0);
    for (std::size_t i = 0; i < numVertices; ++i)
        result[i] = remap[clamped[i]];
    return result;
#endif
}

// Phase-5 m5b: Fixed-vertex Mt-KaHyPar KM1 partitioner (preserves fixed block IDs without remap).
std::optional<std::vector<std::uint32_t>> partitionHypergraphKm1Fixed(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::span<const std::int32_t> fixedVertices,
    std::size_t numBlocks,
    double imbalance,
    std::size_t seed,
    std::size_t solverThreads,
    std::string& error) {
    error.clear();
    if (numVertices == 0)
        return std::vector<std::uint32_t>{};
    if (numBlocks <= 1)
        return std::vector<std::uint32_t>(numVertices, 0);
    if (hyperedgeOffsets.size() != edgeWeights.size() + 1 ||
        hyperedgeOffsets.front() != 0 ||
        hyperedgeOffsets.back() != pins.size() ||
        vertexWeights.size() != numVertices ||
        fixedVertices.size() != numVertices) {
        error = "Invalid fixed hypergraph buffer dimensions";
        return std::nullopt;
    }
#if !WOLVRIX_HAVE_MT_KAHYPAR
    (void)imbalance;
    (void)seed;
    (void)solverThreads;
    error = "wolvrix was built without mt-kahypar support";
    return std::nullopt;
#else
    auto& state = mtKaHyParRuntimeState();
    std::size_t threads = solverThreads ? solverThreads : std::max<std::size_t>(1, std::thread::hardware_concurrency());
    std::call_once(state.initOnce, [&]() {
        mt_kahypar_initialize(threads, false);
        state.activeThreads = threads;
    });
    std::lock_guard<std::mutex> lock(state.solveMutex);

    mt_kahypar_context_t* context = nullptr;
    mt_kahypar_hypergraph_t hg{nullptr, NULLPTR_HYPERGRAPH};
    mt_kahypar_partitioned_hypergraph_t phg{nullptr, NULLPTR_PARTITION};
    mt_kahypar_error_t mtErr{};
    auto cleanup = [&]() {
        if (phg.partitioned_hg != nullptr) {
            mt_kahypar_free_partitioned_hypergraph(phg);
            phg = {nullptr, NULLPTR_PARTITION};
        }
        if (hg.hypergraph != nullptr) {
            mt_kahypar_free_hypergraph(hg);
            hg = {nullptr, NULLPTR_HYPERGRAPH};
        }
        if (context != nullptr) {
            mt_kahypar_free_context(context);
            context = nullptr;
        }
        if (mtErr.msg != nullptr)
            mt_kahypar_free_error_content(&mtErr);
    };

    context = mt_kahypar_context_from_preset(DETERMINISTIC);
    if (context == nullptr) {
        error = "mt_kahypar_context_from_preset(DETERMINISTIC) failed";
        cleanup();
        return std::nullopt;
    }
    mt_kahypar_set_seed(seed);
    mt_kahypar_set_partitioning_parameters(
        context,
        static_cast<mt_kahypar_partition_id_t>(numBlocks),
        imbalance,
        KM1);

    std::vector<mt_kahypar_hyperedge_id_t> apiPins(pins.size());
    for (std::size_t i = 0; i < pins.size(); ++i)
        apiPins[i] = static_cast<mt_kahypar_hyperedge_id_t>(pins[i]);

    const auto numEdges = static_cast<mt_kahypar_hyperedge_id_t>(edgeWeights.size());
    hg = mt_kahypar_create_hypergraph(
        context,
        static_cast<mt_kahypar_hypernode_id_t>(numVertices),
        numEdges,
        hyperedgeOffsets.data(),
        apiPins.empty() ? nullptr : apiPins.data(),
        edgeWeights.empty() ? nullptr : edgeWeights.data(),
        vertexWeights.data(),
        &mtErr);
    if (hg.hypergraph == nullptr) {
        error = "mt_kahypar_create_hypergraph failed: " + takeMtKaHyParError(mtErr);
        cleanup();
        return std::nullopt;
    }

    std::vector<mt_kahypar_partition_id_t> apiFixed(numVertices, -1);
    for (std::size_t i = 0; i < numVertices; ++i)
        apiFixed[i] = static_cast<mt_kahypar_partition_id_t>(fixedVertices[i]);
    if (mt_kahypar_add_fixed_vertices(
            hg, apiFixed.data(), static_cast<mt_kahypar_partition_id_t>(numBlocks), &mtErr) != SUCCESS) {
        error = "mt_kahypar_add_fixed_vertices failed: " + takeMtKaHyParError(mtErr);
        cleanup();
        return std::nullopt;
    }

    phg = mt_kahypar_partition(hg, context, &mtErr);
    if (phg.partitioned_hg == nullptr) {
        error = "mt_kahypar_partition(fixed) failed: " + takeMtKaHyParError(mtErr);
        cleanup();
        return std::nullopt;
    }

    std::vector<mt_kahypar_partition_id_t> raw(numVertices, 0);
    mt_kahypar_get_partition(phg, raw.data());
    cleanup();

    std::vector<std::uint32_t> result(numVertices, 0);
    for (std::size_t i = 0; i < numVertices; ++i) {
        auto b = static_cast<std::int64_t>(raw[i]);
        if (b < 0) b = 0;
        if (b >= static_cast<std::int64_t>(numBlocks))
            b = static_cast<std::int64_t>(numBlocks - 1);
        result[i] = static_cast<std::uint32_t>(b);
    }
    return result;
#endif
}

// Phase-4 P4.3: Warm-Start Mt-KaHyPar V-Cycle Improvement (reuses community-seeded V-cycles).
[[maybe_unused]] std::optional<std::vector<std::uint32_t>> improvePartitionHypergraphKm1(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::span<const std::uint32_t> initialPartition,
    std::size_t numBlocks,
    double imbalance,
    std::size_t numVcycles,
    int seed,
    std::size_t solverThreads,
    std::string& error) {
    if (numBlocks <= 1 || numVertices == 0 || initialPartition.size() != numVertices)
        return std::vector<std::uint32_t>(initialPartition.begin(), initialPartition.end());
    if (hyperedgeOffsets.size() != edgeWeights.size() + 1 ||
        hyperedgeOffsets.front() != 0 ||
        hyperedgeOffsets.back() != pins.size() ||
        vertexWeights.size() != numVertices) {
        error = "Invalid warm-start hypergraph buffer dimensions";
        return std::nullopt;
    }
#if !WOLVRIX_HAVE_MT_KAHYPAR
    (void)imbalance;
    (void)numVcycles;
    (void)seed;
    (void)solverThreads;
    error = "wolvrix was built without mt-kahypar support";
    return std::nullopt;
#else
    auto& state = mtKaHyParRuntimeState();
    std::size_t threads = solverThreads ? solverThreads : std::max<std::size_t>(1, std::thread::hardware_concurrency());
    std::call_once(state.initOnce, [&]() {
        mt_kahypar_initialize(threads, false);
        state.activeThreads = threads;
    });
    std::lock_guard<std::mutex> lock(state.solveMutex);

    mt_kahypar_context_t* context = nullptr;
    mt_kahypar_hypergraph_t hg{nullptr, NULLPTR_HYPERGRAPH};
    mt_kahypar_partitioned_hypergraph_t phg{nullptr, NULLPTR_PARTITION};
    mt_kahypar_error_t mtErr{};
    auto cleanup = [&]() {
        if (phg.partitioned_hg != nullptr) {
            mt_kahypar_free_partitioned_hypergraph(phg);
            phg = {nullptr, NULLPTR_PARTITION};
        }
        if (hg.hypergraph != nullptr) {
            mt_kahypar_free_hypergraph(hg);
            hg = {nullptr, NULLPTR_HYPERGRAPH};
        }
        if (context != nullptr) {
            mt_kahypar_free_context(context);
            context = nullptr;
        }
        if (mtErr.msg != nullptr)
            mt_kahypar_free_error_content(&mtErr);
    };

    context = mt_kahypar_context_from_preset(DETERMINISTIC);
    if (context == nullptr) {
        error = "mt_kahypar_context_from_preset(DETERMINISTIC) failed";
        cleanup();
        return std::nullopt;
    }
    mt_kahypar_set_seed(seed);
    mt_kahypar_set_partitioning_parameters(
        context,
        static_cast<mt_kahypar_partition_id_t>(numBlocks),
        imbalance,
        KM1);

    std::vector<mt_kahypar_hyperedge_id_t> apiPins(pins.size());
    for (std::size_t i = 0; i < pins.size(); ++i)
        apiPins[i] = static_cast<mt_kahypar_hyperedge_id_t>(pins[i]);

    const auto numEdges = static_cast<mt_kahypar_hyperedge_id_t>(edgeWeights.size());
    hg = mt_kahypar_create_hypergraph(
        context,
        static_cast<mt_kahypar_hypernode_id_t>(numVertices),
        numEdges,
        hyperedgeOffsets.data(),
        apiPins.empty() ? nullptr : apiPins.data(),
        edgeWeights.empty() ? nullptr : edgeWeights.data(),
        vertexWeights.data(),
        &mtErr);
    if (hg.hypergraph == nullptr) {
        error = "mt_kahypar_create_hypergraph failed: " + takeMtKaHyParError(mtErr);
        cleanup();
        return std::nullopt;
    }

    std::vector<mt_kahypar_partition_id_t> initPart(numVertices, 0);
    for (std::size_t i = 0; i < numVertices; ++i)
        initPart[i] = static_cast<mt_kahypar_partition_id_t>(
            std::min<std::uint32_t>(static_cast<std::uint32_t>(numBlocks - 1), initialPartition[i]));

    phg = mt_kahypar_create_partitioned_hypergraph(
        hg, context, static_cast<mt_kahypar_partition_id_t>(numBlocks), initPart.data(), &mtErr);
    if (phg.partitioned_hg == nullptr) {
        error = "mt_kahypar_create_partitioned_hypergraph failed: " + takeMtKaHyParError(mtErr);
        cleanup();
        return std::nullopt;
    }

    const auto vcycles = std::clamp<std::size_t>(numVcycles, 1, 8);
    if (mt_kahypar_improve_partition(phg, context, vcycles, &mtErr) != SUCCESS) {
        error = "mt_kahypar_improve_partition failed: " + takeMtKaHyParError(mtErr);
        cleanup();
        return std::nullopt;
    }

    std::vector<mt_kahypar_partition_id_t> raw(numVertices, 0);
    mt_kahypar_get_partition(phg, raw.data());
    cleanup();

    std::vector<std::uint32_t> result(numVertices, 0);
    for (std::size_t i = 0; i < numVertices; ++i) {
        auto b = static_cast<std::int64_t>(raw[i]);
        if (b < 0) b = 0;
        if (b >= static_cast<std::int64_t>(numBlocks))
            b = static_cast<std::int64_t>(numBlocks - 1);
        result[i] = static_cast<std::uint32_t>(b);
    }
    return result;
#endif
}

using namespace core;
using Ids = std::vector<NodeId>;

enum EventClass : uint8_t {
    Top = 0,
    Sparse = 1,
    FastClock = 2,
};

struct Cluster {
    Ids members, pred, succ;
    uint64_t cost = 0, optCost = 0, scenCost = 0, distTop = 0, distTail = 0;
    uint64_t optDistTop = 0, optDistTail = 0;
    uint64_t scenDistTop = 0, scenDistTail = 0;
    std::size_t level = 0;
    std::size_t part = 0;
    std::size_t ccd = 0;
    uint8_t eventClass = EventClass::FastClock;
    bool isolatedTopCall = false;
    bool coldSystemTask = false;
    bool hasWrite = false;
    bool criticalComb = false;
    bool ccdLocked = false;
};

struct Dag {
    std::vector<Cluster> nodes;
    Ids order;
    // Repeated entries count distinct nets, even after the DAG is contracted.
    std::vector<Ids> incoming, outgoing;

    void updateSpan() {
        for (auto u : order) {
            nodes[u].distTop = 0;
            nodes[u].optDistTop = 0;
            nodes[u].scenDistTop = 0;
            for (auto p : nodes[u].pred) {
                nodes[u].distTop = std::max(nodes[u].distTop, nodes[p].distTop + nodes[p].cost);
                nodes[u].optDistTop = std::max(nodes[u].optDistTop, nodes[p].optDistTop + nodes[p].optCost);
                nodes[u].scenDistTop = std::max(nodes[u].scenDistTop, nodes[p].scenDistTop + nodes[p].scenCost);
            }
        }
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const auto u = *it;
            nodes[u].distTail = 0;
            nodes[u].optDistTail = 0;
            nodes[u].scenDistTail = 0;
            for (auto v : nodes[u].succ) {
                nodes[u].distTail = std::max(nodes[u].distTail, nodes[v].cost + nodes[v].distTail);
                nodes[u].optDistTail = std::max(nodes[u].optDistTail, nodes[v].optCost + nodes[v].optDistTail);
                nodes[u].scenDistTail = std::max(nodes[u].scenDistTail, nodes[v].scenCost + nodes[v].scenDistTail);
            }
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

MTaskPlanOptions resolveEnvOptions(MTaskPlanOptions options) {
    const int hierOverride = gMTaskHierOverride.load(std::memory_order_relaxed);
    if (hierOverride >= 0) {
        options.hierarchical = (hierOverride != 0);
    } else if (const auto* v = std::getenv("GRHSIM_MTASK_HIER")) {
        const std::string_view s(v);
        if (s == "0") options.hierarchical = false;
        else if (s == "1") options.hierarchical = true;
    }
    if (const auto* v = std::getenv("GRHSIM_MTASK_CORES_PER_CCD")) {
        if (const auto n = std::strtoull(v, nullptr, 10); n >= 1 && n <= 64)
            options.coresPerCcd = static_cast<std::size_t>(n);
    }
    if (const auto* v = std::getenv("GRHSIM_MTASK_INTER_RATIO")) {
        if (const auto n = std::strtoull(v, nullptr, 10); n >= 1 && n <= 64)
            options.interCcdLatencyRatio = static_cast<std::size_t>(n);
    }
    if (const auto* v = std::getenv("GRHSIM_MTASK_CCD_IMBALANCE")) {
        const double d = std::strtod(v, nullptr);
        if (std::isfinite(d) && d > 0.0 && d <= 0.5)
            options.ccdImbalance = d;
    }
    if (const auto* v = std::getenv("GRHSIM_MTASK_IGNORE_CONST_NETS")) {
        const std::string_view s(v);
        if (s == "0") options.ignoreConstNetsInPlacement = false;
        else if (s == "1") options.ignoreConstNetsInPlacement = true;
    }
    const int targetOverride = gMTaskTargetTasksOverride.load(std::memory_order_relaxed);
    if (targetOverride >= 0) {
        options.targetTasks = static_cast<std::size_t>(targetOverride);
    } else if (const auto* v = std::getenv("GRHSIM_MTASK_TARGET_TASKS")) {
        const auto n = std::strtoull(v, nullptr, 10);
        if (n <= 65536)
            options.targetTasks = static_cast<std::size_t>(n);
    }
    const int nbaModeOverride = gSelectiveNbaModeOverride.load(std::memory_order_relaxed);
    if (nbaModeOverride >= 0) {
        options.selectiveNbaMode = static_cast<SelectiveNbaMode>(nbaModeOverride);
    } else if (const auto* v = std::getenv("GRHSIM_SELECTIVE_NBA_MODE")) {
        const std::string_view s(v);
        if (s == "off" || s == "0") options.selectiveNbaMode = SelectiveNbaMode::Off;
        else if (s == "depth44") options.selectiveNbaMode = SelectiveNbaMode::Depth44;
        else if (s == "war-hub") options.selectiveNbaMode = SelectiveNbaMode::WarHub;
        else if (s == "cp-weighted" || s == "weighted-cp") options.selectiveNbaMode = SelectiveNbaMode::CpWeighted;
        else if (s == "hot-xc" || s == "1") options.selectiveNbaMode = SelectiveNbaMode::HotXc;
    }
    const int nbaMaxXcOverride = gSelectiveNbaMaxXcOverride.load(std::memory_order_relaxed);
    if (nbaMaxXcOverride >= 0) {
        options.selectiveNbaMaxXc = static_cast<std::size_t>(nbaMaxXcOverride);
    } else if (const auto* v = std::getenv("GRHSIM_SELECTIVE_NBA_MAX_XC")) {
        const auto n = std::strtoull(v, nullptr, 10);
        if (n <= 100000)
            options.selectiveNbaMaxXc = static_cast<std::size_t>(n);
    }
    const int nbaWarCapOverride = gSelectiveNbaWarCapOverride.load(std::memory_order_relaxed);
    if (nbaWarCapOverride >= 0) {
        options.selectiveNbaWarCap = static_cast<std::size_t>(nbaWarCapOverride);
    } else if (const auto* v = std::getenv("GRHSIM_SELECTIVE_NBA_WAR_CAP")) {
        const auto n = std::strtoull(v, nullptr, 10);
        if (n <= 100000)
            options.selectiveNbaWarCap = static_cast<std::size_t>(n);
    }
    const int nbaBudgetOverride = gSelectiveNbaBudgetOverride.load(std::memory_order_relaxed);
    if (nbaBudgetOverride >= 0) {
        options.selectiveNbaBudget = static_cast<std::size_t>(nbaBudgetOverride);
    } else if (const auto* v = std::getenv("GRHSIM_SELECTIVE_NBA_BUDGET")) {
        const auto n = std::strtoull(v, nullptr, 10);
        if (n <= 100000)
            options.selectiveNbaBudget = static_cast<std::size_t>(n);
    }
    if (const auto* v = std::getenv("GRHSIM_PRODUCER_FIRST_LANES")) {
        if (std::string_view(v) == "0") options.producerFirstLanes = false;
        else if (std::string_view(v) == "1") options.producerFirstLanes = true;
    }
    if (const auto* v = std::getenv("GRHSIM_SCENARIO_SCHEDULE")) {
        if (std::string_view(v) == "0") options.scenarioSchedule = false;
        else if (std::string_view(v) == "1") options.scenarioSchedule = true;
    }
    const int km1RoundsOverride = gMTaskKm1RoundsOverride.load(std::memory_order_relaxed);
    if (km1RoundsOverride > 0) {
        options.km1Rounds = static_cast<std::size_t>(km1RoundsOverride);
    } else if (const auto* v = std::getenv("GRHSIM_MTASK_KM1_ROUNDS")) {
        if (const auto n = std::strtoull(v, nullptr, 10); n >= 1 && n <= 4)
            options.km1Rounds = static_cast<std::size_t>(n);
    }
    auto readBool = [](const char* name, bool& dst) {
        if (const auto* v = std::getenv(name); v && v[0] != '\0') {
            const std::string_view sv(v);
            if (sv == "0" || sv == "false" || sv == "off") dst = false;
            else if (sv == "1" || sv == "true" || sv == "on") dst = true;
        }
    };
    auto readSize = [](const char* name, std::size_t& dst, std::size_t lo, std::size_t hi) {
        if (const auto* v = std::getenv(name); v && v[0] != '\0') {
            char* end = nullptr;
            const auto n = std::strtoull(v, &end, 10);
            if (end && end != v && n >= lo && n <= hi)
                dst = static_cast<std::size_t>(n);
        }
    };
    auto readDouble = [](const char* name, double& dst, double lo, double hi) {
        if (const auto* v = std::getenv(name); v && v[0] != '\0') {
            char* end = nullptr;
            const double d = std::strtod(v, &end);
            if (end && end != v && std::isfinite(d) && d >= lo && d <= hi)
                dst = d;
        }
    };
    readBool("GRHSIM_SPINE_SEGMENTS", options.spineSegments);
    readSize("GRHSIM_SPINE_TOPK", options.spineTopK, 1, 16);
    readSize("GRHSIM_SPINE_MAX_SEGMENT", options.spineMaxSegment, 1, 8);
    readBool("GRHSIM_SPINE_COUNTERSWAP", options.spineCounterSwap);
    readSize("GRHSIM_WAR_PRE_BUDGET", options.warPreBudget, 0, 1024);
    readSize("GRHSIM_WAR_TOTAL_BUDGET", options.warTotalBudget, 0, 4096);
    readBool("GRHSIM_WAR_POST_XC", options.warPostXc);
    readBool("GRHSIM_WAR_SPARSE_ONLY", options.warSparseOnly);
    readSize("GRHSIM_WAR_PRE_FANOUT", options.warPreFanout, 1, 4096);
    readSize("GRHSIM_WAR_POST_FANOUT", options.warPostFanout, 1, 4096);
    readSize("GRHSIM_WAR_HI16_MAX", options.warHi16Max, 0, 512);
    readBool("GRHSIM_MULTI_WL_BALANCE", options.multiWlBalance);
    readBool("GRHSIM_CP_WEIGHTED_KM1", options.cpWeightedKm1);
    readDouble("GRHSIM_CCD_RATIO_MAX", options.ccdRatioMax, 1.02, 4.0);
    readDouble("GRHSIM_CCD_RATIO_PREPACK", options.ccdRatioPrepack, 1.02, 4.0);
    readBool("GRHSIM_MODE_SLOT_ORDER", options.modeSlotOrder);
    readBool("GRHSIM_MODE_SLOT_ORDER_8T", options.modeSlotOrder8t);
    readSize("GRHSIM_JOINT_COOPT_ITERS", options.jointCooptIters, 0, 4);
    readSize("GRHSIM_JOINT_VCYCLES", options.jointVcycles, 1, 8);
    readDouble("GRHSIM_JOINT_DAMPING", options.jointDamping, 0.0, 1.0);
    readBool("GRHSIM_INTRA_CCD_FREE_READ", options.intraCcdFreeRead);
    readBool("GRHSIM_CCD_REPCUT", options.ccdRepcut);
    readSize("GRHSIM_CCD_REPCUT_MAX_OPS", options.ccdRepcutMaxOps, 1, 64);
    readDouble("GRHSIM_CCD_REPCUT_BUDGET", options.ccdRepcutBudget, 0.0, 0.25);
    return options;
}

std::pair<std::size_t, std::size_t> effectiveTopology(const Schedule& schedule,
                                                      const MTaskPlanOptions& options) noexcept {
    const auto threads = schedule.simThreads;
    if (schedule.cacheGroups > 1 && threads % schedule.cacheGroups == 0)
        return {schedule.cacheGroups, threads / schedule.cacheGroups};
    if (schedule.cacheGroups == 1 && threads >= 2 * options.coresPerCcd &&
        threads % options.coresPerCcd == 0)
        return {threads / options.coresPerCcd, options.coresPerCcd};
    return {1, threads};
}

// Rebuild the two order chains over the surviving boxes. A skipped
// writer or effect may have been the only link between two live tasks.
template<typename Keep, typename Add>
void visitEdges(const Graph& graph, const Schedule& schedule, Keep keep, Add add) {
    auto emit = [&](NodeId u, NodeId v, std::size_t fanout, bool war) {
        if constexpr (std::invocable<Add&, NodeId, NodeId, std::size_t, bool>)
            add(u, v, fanout, war);
        else
            add(u, v, fanout);
    };
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode || !keep(row.producer)) continue;
        for (auto v : row.consumers)
            if (keep(v)) emit(row.producer, v, row.consumers.size(), false);
    }
    for (std::size_t s = 0; s < schedule.states.size(); ++s) {
        const auto& state = schedule.states[s];
        if (requiresComputeWar(graph, schedule, s)) {
            for (auto reader : state.readers) {
                if (!keep(reader)) continue;
                for (auto writer : state.writers)
                    if (keep(writer)) emit(reader, writer, state.readers.size() * state.writers.size(), true);
            }
        }
        NodeId previous = noNode;
        for (auto writer : state.writers) {
            if (!keep(writer)) continue;
            if (previous != noNode) emit(previous, writer, 1, false);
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
        if (previous != noNode) emit(previous, it->second, 1, false);
        previous = it->second;
    }
}

double computeNodeWakeProb(const Schedule& schedule, NodeId u, const guide::Model* model) {
    if (!model || !model->sampleCount())
        return 1.0;
    return model->supernodeRobustWakeProb(schedule.nodes[u].members);
}

Dag supernodes(const Graph& graph, const Schedule& schedule, MTaskSchedule& plan,
               const guide::Model* model, bool includeAllFanoutIncoming) {
    Dag dag;
    dag.nodes.resize(schedule.nodes.size());
    dag.incoming.resize(dag.nodes.size());
    dag.outgoing.resize(dag.nodes.size());
    const bool hasGuide = model && model->sampleCount() > 0;
    // Classify supernodes into Top / Sparse (detector fanout <= 64) / FastClock matching skeleton.cpp:3118.
    std::unordered_map<uint32_t, std::size_t> detectorFanout;
    for (auto u : schedule.compute) {
        if (u >= dag.nodes.size() || !schedule.nodes[u].snEvent || !dag.nodes[u].members.empty())
            throw std::invalid_argument("Invalid Compute supernode in MTask input");
        for (auto det : schedule.nodes[u].snEvent->detectors)
            ++detectorFanout[det.index];
    }
    for (auto u : schedule.compute) {
        auto& node = dag.nodes[u];
        node.members.push_back(u);
        const auto& ev = *schedule.nodes[u].snEvent;
        if (ev.kind == EventKind::Top) {
            node.eventClass = EventClass::Top;
        } else {
            bool isSparse = false;
            for (auto det : ev.detectors) {
                if (detectorFanout[det.index] <= 64) {
                    isSparse = true;
                    break;
                }
            }
            node.eventClass = isSparse ? EventClass::Sparse : EventClass::FastClock;
        }
        node.hasWrite = (schedule.nodes[u].kind == NodeKind::Write);
        if (schedule.nodes[u].kind == NodeKind::Call) {
            for (auto op : schedule.nodes[u].members) {
                const auto kind = graph.opKind(op);
                if (kind == dialect::grhsim::op::dpicCall && node.eventClass == EventClass::Top)
                    node.isolatedTopCall = true;
                if (kind == dialect::grhsim::op::systemTask)
                    node.coldSystemTask = true;
            }
        }
        node.cost = computeNodeCost(graph, schedule.nodes[u]);
        if (hasGuide) {
            const auto rawOpt = model->calibratedNodeWeight(node.cost, schedule.nodes[u].members);
            // Guard against extreme weight outliers starving a CCD/core while preserving
            // full dynamic range for real cold nodes (down to 1) and hot decoders (up to 64k).
            const uint64_t maxSane = std::max<uint64_t>(node.cost * 8, 65536);
            node.optCost = std::clamp<uint64_t>(rawOpt, 1, maxSane);
        } else {
            node.optCost = node.cost;
        }
        plan.totalCost += node.cost;
    }
    const std::size_t fanoutLimit = includeAllFanoutIncoming ? 1024 : 32;
    const auto add = [&](NodeId u, NodeId v, std::size_t fanout = 1) {
        if (u == noNode || u == v)
            return;
        if (u >= dag.nodes.size() || v >= dag.nodes.size())
            throw std::invalid_argument("Invalid MTask dependency");
        dag.nodes[u].succ.push_back(v);
        if (fanout <= fanoutLimit) {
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
        if (!hasGuide)
            node.optCost += extra;
        plan.totalCost += extra;
    }
    dag.updateSpan();
    return dag;
}

// Each sweep maps a node directly to its surviving representative. Rebuild
// adjacency once per sweep instead of moving edges after each contraction.
template<typename Sweep>
void contract(Dag& dag, std::size_t target, uint64_t cap, uint64_t cpCap, bool lockCcd, Sweep sweep,
              uint64_t optCpCap = UINT64_MAX / 4, uint64_t topCap = UINT64_MAX / 4,
              uint64_t scenCpCap = UINT64_MAX / 4) {
    auto count = dag.order.size();
    if (count <= target)
        return;
    auto& nodes = dag.nodes;
    Ids owner(nodes.size());
    std::iota(owner.begin(), owner.end(), NodeId{0});
    sweep([&](NodeId u, NodeId into) {
        const auto root = owner[into];
        if (u == root)
            return false;
        if (nodes[u].isolatedTopCall || nodes[root].isolatedTopCall)
            return false;
        // W4.3 Level-1 early-release barrier: never re-absorb a critical pure combinational
        // producer into a Write box (so pure outputs publish before deferred register commits).
        if ((nodes[u].criticalComb && nodes[root].hasWrite) ||
            (nodes[root].criticalComb && nodes[u].hasWrite))
            return false;
        if (nodes[u].eventClass != nodes[root].eventClass)
            return false;
        if (lockCcd && nodes[u].ccd != nodes[root].ccd)
            return false;
        const bool isPinnedTop = lockCcd && nodes[u].eventClass == EventClass::Top;
        const bool exemptSpan = isPinnedTop || nodes[u].eventClass == EventClass::Sparse;
        const auto effCap = isPinnedTop ? std::min(cap, topCap) : cap;
        const auto effCpCap = exemptSpan ? UINT64_MAX / 4 : cpCap;
        const auto effOptCpCap = exemptSpan ? UINT64_MAX / 4 : optCpCap;
        const auto effScenCpCap = exemptSpan ? UINT64_MAX / 4 : scenCpCap;
        const auto newCost = nodes[u].cost + nodes[root].cost;
        const auto newTop = std::max(nodes[u].distTop, nodes[root].distTop);
        const auto newTail = std::max(nodes[u].distTail, nodes[root].distTail);
        const auto newOptCost = nodes[u].optCost + nodes[root].optCost;
        const auto newOptTop = std::max(nodes[u].optDistTop, nodes[root].optDistTop);
        const auto newOptTail = std::max(nodes[u].optDistTail, nodes[root].optDistTail);
        const auto newScenCost = nodes[u].scenCost + nodes[root].scenCost;
        const auto newScenTop = std::max(nodes[u].scenDistTop, nodes[root].scenDistTop);
        const auto newScenTail = std::max(nodes[u].scenDistTail, nodes[root].scenDistTail);
        if (count == target || newCost > effCap || newTop + newCost + newTail > effCpCap ||
            newOptTop + newOptCost + newOptTail > effOptCpCap ||
            newScenTop + newScenCost + newScenTail > effScenCpCap)
            return false;
        owner[u] = root;
        nodes[root].cost = newCost;
        nodes[root].optCost = newOptCost;
        nodes[root].scenCost = newScenCost;
        nodes[root].distTop = newTop;
        nodes[root].distTail = newTail;
        nodes[root].optDistTop = newOptTop;
        nodes[root].optDistTail = newOptTail;
        nodes[root].scenDistTop = newScenTop;
        nodes[root].scenDistTail = newScenTail;
        --count;
        return true;
    });
    if (count == dag.order.size())
        return;

    std::vector<Cluster> next(nodes.size());
    for (auto u : dag.order) {
        const auto r = owner[u];
        auto& group = next[r];
        group.cost = nodes[r].cost;
        group.optCost = nodes[r].optCost;
        group.scenCost = nodes[r].scenCost;
        group.part = nodes[r].part;
        group.ccd = nodes[r].ccd;
        group.eventClass = nodes[r].eventClass;
        group.isolatedTopCall = group.isolatedTopCall || nodes[u].isolatedTopCall;
        group.coldSystemTask = group.coldSystemTask || nodes[u].coldSystemTask;
        group.hasWrite = group.hasWrite || nodes[u].hasWrite;
        group.criticalComb = group.criticalComb || nodes[u].criticalComb;
        group.ccdLocked = group.ccdLocked || nodes[u].ccdLocked;
        group.members.insert(group.members.end(), nodes[u].members.begin(), nodes[u].members.end());
        for (auto v : nodes[u].succ)
            if (r != owner[v])
                group.succ.push_back(owner[v]);
    }
    nodes.swap(next);
    dag.rebuild();
}

// Legacy label-propagation placement (preserved for T <= 8 / non-hierarchical).
void placeLegacy(Dag& dag, std::size_t threads, uint64_t total) {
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
    for (auto u : dag.order) {
        dag.nodes[u].part = part[u];
        dag.nodes[u].ccd = 0;
    }
}

struct CanonicalHypergraph {
    std::vector<std::size_t> offsets;
    std::vector<uint32_t> pins;
    std::vector<int32_t> edgeWeights;
    std::vector<int32_t> vertexWeights;
    std::vector<NodeId> localToNode;
};

struct RawNet {
    std::vector<uint32_t> pins;
    uint64_t weight = 1;
};

std::vector<int32_t> quantizePositiveWeights(std::span<const uint64_t> raw, uint64_t maxSum) {
    uint64_t sum = 0;
    for (auto w : raw)
        sum += std::max<uint64_t>(1, w);
    std::vector<int32_t> out(raw.size(), 1);
    if (sum == 0)
        return out;
    const double scale = sum > maxSum ? static_cast<double>(maxSum) / static_cast<double>(sum) : 1.0;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const double scaled = std::max(1.0, static_cast<double>(std::max<uint64_t>(1, raw[i])) * scale);
        out[i] = static_cast<int32_t>(std::min<double>(scaled, static_cast<double>(INT32_MAX / 4)));
    }
    return out;
}

struct ScenarioBaseWeights {
    std::size_t K = 0;
    std::size_t numOrig = 0;
    std::vector<uint32_t> dur;
    std::vector<double> weights;
    // Phase-4 P4.1: Canonical 4D multi-workload fixed-point load vectors (1/16 tick).
    std::size_t numWl = 0;
    std::size_t numDims = 1;
    std::vector<uint32_t> wlOf;
    std::vector<double> wlWeightSum;
    std::vector<Load4> nodeLoad4;
};

CanonicalHypergraph buildPlacementHypergraph(const Graph& graph, const Schedule& schedule,
                                             const Dag& dag, const guide::Model* model,
                                             const MTaskPlanOptions& options,
                                             const std::vector<bool>* skipStateRw = nullptr,
                                             bool excludeTop = false,
                                             const ScenarioBaseWeights* scenAudit = nullptr,
                                             const guide::HotModeFeedback* hotFb = nullptr,
                                             double fbDamping = 0.65) {
    CanonicalHypergraph hg;
    const auto n = dag.nodes.size();
    std::vector<uint32_t> nodeToLocal(n, UINT32_MAX);
    // Assign local IDs strictly in ascending NodeId order (invariant to boundary permutation!).
    for (NodeId u = 0; u < n; ++u) {
        if (dag.nodes[u].members.empty())
            continue;
        if (excludeTop && dag.nodes[u].eventClass == EventClass::Top)
            continue;
        nodeToLocal[u] = static_cast<uint32_t>(hg.localToNode.size());
        hg.localToNode.push_back(u);
    }
    const auto nv = hg.localToNode.size();
    const bool hasGuide = model && model->sampleCount() > 0;
    const auto samples = hasGuide ? model->sampleCount() : 0;

    std::vector<uint64_t> rawVertexWeights(nv, 1);
    std::vector<double> nodeWake(nv, 1.0);
    // Phase-5 m5b: Keep Mt-KaHyPar 95% pure live ticks (+5% gentle static tie-break) so
    // Mt-KaHyPar guarantees <= 1.12x live balance right out of the box without trading live work
    // against cold dead-code islands; Stage-B Connected Cold Cluster Equalizer then balances
    // static L3/task footprint to <= 1.65x while strictly preserving <= 1.12x 4D live balance!
    uint64_t sumScen = 0, sumOpt = 0, sumLive16 = 0, sumStatCost = 0;
    const bool hasLoad4 = scenAudit && !scenAudit->nodeLoad4.empty();
    const std::size_t loadOverallDim = hasLoad4 ? (scenAudit->numDims - 1) : 0;
    bool anyFastHg = false;
    for (std::size_t i = 0; i < nv; ++i) {
        if (dag.nodes[hg.localToNode[i]].eventClass == EventClass::FastClock) {
            anyFastHg = true;
            break;
        }
    }
    if (hasGuide) {
        for (std::size_t i = 0; i < nv; ++i) {
            const auto u = hg.localToNode[i];
            if (anyFastHg && dag.nodes[u].eventClass != EventClass::FastClock)
                continue;
            sumStatCost += dag.nodes[u].cost;
            if (options.multiWlBalance) {
                uint64_t l16 = 0;
                if (hasLoad4) {
                    for (auto m : dag.nodes[u].members)
                        if (m < scenAudit->nodeLoad4.size())
                            l16 += scenAudit->nodeLoad4[m].v[loadOverallDim];
                }
                if (l16 == 0) {
                    uint64_t sc = dag.nodes[u].scenCost > 0 ? dag.nodes[u].scenCost : dag.nodes[u].optCost;
                    if (dag.nodes[u].coldSystemTask) sc = std::min(sc, dag.nodes[u].optCost);
                    l16 = std::max<uint64_t>(1, sc * 16);
                }
                sumLive16 += l16;
            } else {
                const uint64_t sc = dag.nodes[u].scenCost > 0 ? dag.nodes[u].scenCost : dag.nodes[u].optCost;
                sumScen += dag.nodes[u].coldSystemTask ? std::min(sc, dag.nodes[u].optCost) : sc;
                sumOpt += dag.nodes[u].optCost;
            }
        }
    }
    const double optToScenScale = (sumOpt > 0 && sumScen > 0)
        ? (static_cast<double>(sumScen) / static_cast<double>(sumOpt))
        : 1.0;
    const double staticRegFrac = [&] {
        if (const auto* v = std::getenv("GRHSIM_MTASK_STATIC_REG"); v && v[0] != '\0') {
            char* end = nullptr;
            const double d = std::strtod(v, &end);
            if (end && end != v && std::isfinite(d) && d >= 0.0 && d <= 2.0)
                return d;
        }
        return (options.coresPerCcd > 0 && schedule.simThreads / options.coresPerCcd == 2) ? 0.35 : 0.16;
    }();
    const bool useMaxEnv = [&] {
        if (const auto* v = std::getenv("GRHSIM_MTASK_MAX_ENV"); v && v[0] != '\0')
            return v[0] != '0';
        return false;
    }();
    const double staticToLiveScale = (sumStatCost > 0 && sumLive16 > 0)
        ? (staticRegFrac * static_cast<double>(sumLive16) / static_cast<double>(sumStatCost))
        : 0.0;
    for (std::size_t i = 0; i < nv; ++i) {
        const auto u = hg.localToNode[i];
        if (hasGuide) {
            nodeWake[i] = computeNodeWakeProb(schedule, u, model);
            if (anyFastHg && dag.nodes[u].eventClass != EventClass::FastClock) {
                rawVertexWeights[i] = 1;
                continue;
            }
            if (options.multiWlBalance) {
                uint64_t live16 = 0;
                if (hasLoad4) {
                    for (auto m : dag.nodes[u].members)
                        if (m < scenAudit->nodeLoad4.size())
                            live16 += scenAudit->nodeLoad4[m].v[loadOverallDim];
                }
                if (live16 == 0) {
                    uint64_t sc = dag.nodes[u].scenCost > 0 ? dag.nodes[u].scenCost : dag.nodes[u].optCost;
                    if (dag.nodes[u].coldSystemTask)
                        sc = std::min(sc, dag.nodes[u].optCost);
                    live16 = std::max<uint64_t>(1, sc * 16);
                }
                if (hotFb && !hotFb->nodes.empty()) {
                    double fbTicks = 0.0;
                    for (auto m : dag.nodes[u].members)
                        if (m < hotFb->nodes.size())
                            fbTicks += std::clamp(hotFb->nodes[m].modeMeanTicks, 0.0625, 65536.0);
                    if (fbTicks > 0.0) {
                        const double fb16 = fbTicks * 16.0;
                        live16 = std::max<uint64_t>(1, static_cast<uint64_t>(
                            std::llround((1.0 - fbDamping) * static_cast<double>(live16) + fbDamping * fb16)));
                    }
                }
                const uint64_t statReg = static_cast<uint64_t>(
                    std::llround(static_cast<double>(dag.nodes[u].cost) * staticToLiveScale));
                rawVertexWeights[i] = std::max<uint64_t>(
                    1, useMaxEnv ? std::max(live16, statReg) : (live16 + statReg));
            } else {
                uint64_t sc = dag.nodes[u].scenCost > 0 ? dag.nodes[u].scenCost : dag.nodes[u].optCost;
                if (dag.nodes[u].coldSystemTask)
                    sc = std::min(sc, dag.nodes[u].optCost);
                const uint64_t optScaled = std::max<uint64_t>(
                    1, static_cast<uint64_t>(std::llround(static_cast<double>(dag.nodes[u].optCost) * optToScenScale)));
                rawVertexWeights[i] = std::max<uint64_t>(1, sc + optScaled + dag.nodes[u].cost / 24);
            }
        } else {
            // Static vertex-weight proxy matching offline KMHv3 experiments: 2*|members| + 4 + broadcast
            rawVertexWeights[i] = std::max<uint64_t>(1, dag.nodes[u].cost);
        }
    }
    hg.vertexWeights = quantizePositiveWeights(rawVertexWeights, uint64_t{1} << 29);

    // Phase-5 P5C.3: Compute raw critical-path span for CP-slack edge weight amplification!
    uint64_t rawScenCP = 0;
    if (options.cpWeightedKm1 && hasGuide) {
        for (std::size_t i = 0; i < nv; ++i) {
            const auto u = hg.localToNode[i];
            const uint64_t sp = dag.nodes[u].scenDistTop + dag.nodes[u].scenCost + dag.nodes[u].scenDistTail;
            if (sp > rawScenCP) rawScenCP = sp;
        }
    }

    constexpr std::size_t kFullPinLimit = 1024;
    constexpr std::size_t kSubnetChunk = 256;
    std::vector<RawNet> nets;
    nets.reserve(schedule.boundaries.size() + schedule.states.size());

    auto emitNet = [&](std::vector<uint32_t> pins, uint64_t weight) {
        if (pins.size() < 2)
            return;
        std::ranges::sort(pins);
        pins.erase(std::unique(pins.begin(), pins.end()), pins.end());
        if (pins.size() < 2)
            return;
        nets.push_back({std::move(pins), std::max<uint64_t>(1, weight)});
    };

    // Phase-5 m5c: Physical unconditional cross-CCD sync-wait floor on C >= 4.
    // Even a low-toggle dependency edge generates an unconditional cross-CCD atomic wait
    // on 100% of cycles in ComputePlan; pricing every edge at (syncFloor + togglePayload)
    // prevents Mt-KaHyPar from trading 100 cold sync edges for 1 hot edge AND keeps cold
    // modules naturally co-located with their hot subsystems!
    const uint64_t syncFloor = [&] {
        if (const auto* v = std::getenv("GRHSIM_MTASK_SYNC_FLOOR"); v && v[0] != '\0')
            return static_cast<uint64_t>(std::strtoull(v, nullptr, 10));
        return (options.coresPerCcd > 0 && schedule.simThreads / options.coresPerCcd >= 4)
            ? uint64_t{5000}
            : uint64_t{0};
    }();
    const bool useCpWeightKm1 = [&] {
        if (const auto* v = std::getenv("GRHSIM_CP_WEIGHTED_KM1"); v && v[0] != '\0')
            return options.cpWeightedKm1;
        return syncFloor == 0 && options.cpWeightedKm1;
    }();

    // 1. Data boundaries (all fanouts included; skip immutable constants for placement affinity).
    for (std::size_t rowIdx = 0; rowIdx < schedule.boundaries.size(); ++rowIdx) {
        const auto& row = schedule.boundaries[rowIdx];
        if (row.producer == noNode || row.producer >= n)
            continue;
        const auto prodLocal = nodeToLocal[row.producer];
        if (prodLocal == UINT32_MAX)
            continue;
        if (options.ignoreConstNetsInPlacement && isImmutableConstantValue(graph, row.value, false))
            continue;
        std::vector<uint32_t> consumers;
        consumers.reserve(row.consumers.size());
        for (auto v : row.consumers) {
            if (v < n && nodeToLocal[v] != UINT32_MAX && nodeToLocal[v] != prodLocal)
                consumers.push_back(nodeToLocal[v]);
        }
        if (consumers.empty())
            continue;
        std::ranges::sort(consumers);
        consumers.erase(std::unique(consumers.begin(), consumers.end()), consumers.end());

        const auto fanout = consumers.size();
        uint64_t weight = 1;
        if (hasGuide) {
            weight = row.value
                ? std::max<uint64_t>(1, model->calibratedBoundaryWeight(row.value, fanout, /*applyFanoutFactor=*/true))
                : 1000;
            // Iter-2 HotModeFeedback: damp activation-free plainStore boundaries toward physical payload floor!
            if (hotFb && rowIdx < hotFb->boundaries.size() && hotFb->boundaries[rowIdx].plainStore != 0) {
                const double payloadFloor = std::max(1.0, hotFb->boundaries[rowIdx].modeCutWeight);
                const double damped = (1.0 - fbDamping) * static_cast<double>(weight) + fbDamping * payloadFloor;
                weight = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(damped)));
            }
            weight += syncFloor;
            // CP-slack amplification: protect zero-slack critical boundaries up to 4x intra-CCD
            // when not using uniform physical sync-floor weighting.
            if (useCpWeightKm1 && rawScenCP > 0) {
                const uint64_t prodEnd = dag.nodes[row.producer].scenDistTop + dag.nodes[row.producer].scenCost;
                uint64_t bestPath = 0;
                for (uint32_t ci : consumers) {
                    const auto cv = hg.localToNode[ci];
                    const uint64_t pathLen = prodEnd + dag.nodes[cv].scenCost + dag.nodes[cv].scenDistTail;
                    if (pathLen > bestPath) bestPath = pathLen;
                }
                const double slack = bestPath < rawScenCP ? static_cast<double>(rawScenCP - bestPath) : 0.0;
                const double cpMult = 1.0 + 3.0 * std::exp(-slack / std::max(1.0, 0.10 * static_cast<double>(rawScenCP)));
                weight = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(static_cast<double>(weight) * cpMult)));
            }
        }

        if (fanout + 1 <= kFullPinLimit) {
            consumers.push_back(prodLocal);
            emitNet(std::move(consumers), weight);
        } else {
            // Deterministic 256-pin subnets sorted by (eventKind, localId) so giant nets still guide placement.
            std::ranges::sort(consumers, {}, [&](uint32_t idx) {
                const auto u = hg.localToNode[idx];
                const auto ek = static_cast<uint8_t>(schedule.nodes[u].snEvent->kind);
                return std::pair{ek, idx};
            });
            const std::size_t chunks = (fanout + kSubnetChunk - 1) / kSubnetChunk;
            const uint64_t subW = std::max<uint64_t>(
                1, static_cast<uint64_t>(std::llround(static_cast<double>(weight) / std::sqrt(static_cast<double>(chunks)))));
            for (std::size_t start = 0; start < fanout; start += kSubnetChunk) {
                const std::size_t end = std::min(fanout, start + kSubnetChunk);
                std::vector<uint32_t> sub;
                sub.reserve(end - start + 1);
                sub.push_back(prodLocal);
                sub.insert(sub.end(), consumers.begin() + static_cast<std::ptrdiff_t>(start),
                           consumers.begin() + static_cast<std::ptrdiff_t>(end));
                emitNet(std::move(sub), subW);
            }
        }
    }

    // 2. State RW locality nets + writer chains.
    for (std::size_t stateIdx = 0; stateIdx < schedule.states.size(); ++stateIdx) {
        if (skipStateRw && (*skipStateRw)[stateIdx])
            continue;
        const auto& state = schedule.states[stateIdx];
        if (state.writers.empty())
            continue;
        std::vector<uint32_t> pins;
        pins.reserve(state.readers.size() + state.writers.size());
        double maxWriterWake = 0.0;
        for (auto r : state.readers)
            if (r < n && nodeToLocal[r] != UINT32_MAX)
                pins.push_back(nodeToLocal[r]);
        uint32_t prevW = UINT32_MAX;
        for (auto w : state.writers) {
            if (w >= n || nodeToLocal[w] == UINT32_MAX)
                continue;
            const auto wl = nodeToLocal[w];
            pins.push_back(wl);
            maxWriterWake = std::max(maxWriterWake, nodeWake[wl]);
            if (prevW != UINT32_MAX && prevW != wl)
                emitNet({prevW, wl}, hasGuide ? 400 : 4);
            prevW = wl;
        }
        const uint64_t stateWeight = hasGuide
            ? ((model->source() == guide::ModelSource::BoolDiff && state.declaration
                ? model->calibratedStateWeight(state.declaration)
                : std::max<uint64_t>(2, static_cast<uint64_t>(std::llround(20.0 + 1000.0 * maxWriterWake)))) + syncFloor)
            : 2;
        if (pins.size() <= kFullPinLimit) {
            emitNet(std::move(pins), stateWeight);
        } else {
            std::ranges::sort(pins);
            pins.erase(std::unique(pins.begin(), pins.end()), pins.end());
            const auto anchor = nodeToLocal[state.writers.front()];
            const std::size_t chunks = (pins.size() + kSubnetChunk - 1) / kSubnetChunk;
            const uint64_t subW = std::max<uint64_t>(
                1, static_cast<uint64_t>(std::llround(static_cast<double>(stateWeight) / std::sqrt(static_cast<double>(chunks)))));
            for (std::size_t start = 0; start < pins.size(); start += kSubnetChunk) {
                const std::size_t end = std::min(pins.size(), start + kSubnetChunk);
                std::vector<uint32_t> sub;
                sub.reserve(end - start + 1);
                sub.push_back(anchor);
                sub.insert(sub.end(), pins.begin() + static_cast<std::ptrdiff_t>(start),
                           pins.begin() + static_cast<std::ptrdiff_t>(end));
                emitNet(std::move(sub), subW);
            }
        }
    }

    // 3. Unrelaxed external effect chain.
    std::unordered_map<OperationId, uint32_t, OperationIdHash> effectOwner;
    for (std::size_t i = 0; i < nv; ++i) {
        const auto u = hg.localToNode[i];
        for (auto op : schedule.nodes[u].members)
            if (operationEffect(graph, op) == OpEffect::External)
                effectOwner.emplace(op, static_cast<uint32_t>(i));
    }
    uint32_t prevEff = UINT32_MAX;
    for (auto op : orderedEffects(graph)) {
        const auto it = effectOwner.find(op);
        if (it == effectOwner.end() || relaxEffectOrder(graph, op, schedule.threadsDpi))
            continue;
        if (prevEff != UINT32_MAX && prevEff != it->second)
            emitNet({prevEff, it->second}, hasGuide ? 800 : 8);
        prevEff = it->second;
    }

    // Sort nets canonically and merge duplicate pin sets (guarantees permutation invariance).
    std::ranges::sort(nets, [](const RawNet& a, const RawNet& b) {
        return a.pins < b.pins;
    });
    std::vector<uint64_t> mergedWeights;
    hg.offsets.push_back(0);
    for (std::size_t i = 0; i < nets.size();) {
        uint64_t wsum = nets[i].weight;
        std::size_t j = i + 1;
        while (j < nets.size() && nets[j].pins == nets[i].pins) {
            wsum = std::min<uint64_t>(uint64_t{1} << 40, wsum + nets[j].weight);
            ++j;
        }
        hg.pins.insert(hg.pins.end(), nets[i].pins.begin(), nets[i].pins.end());
        hg.offsets.push_back(hg.pins.size());
        mergedWeights.push_back(wsum);
        i = j;
    }
    hg.edgeWeights = quantizePositiveWeights(mergedWeights, uint64_t{1} << 29);
    return hg;
}

bool placeHierarchicalKm1(const Graph& graph, const Schedule& schedule, Dag& dag,
                          std::size_t threads, const guide::Model* model,
                          const MTaskPlanOptions& options,
                          const std::vector<bool>* skipStateRw = nullptr,
                          ScenarioBaseWeights* scenAudit = nullptr) {
    if (!hasMtKaHyPar())
        return false;
    const auto B = options.coresPerCcd;
    const auto C = threads / B;
    if (C < 2 || C * B != threads)
        return false;

    // Pin pure-Top supernodes onto CCD 0 (spread across cores 0..B-1 by LPT) whenever non-Top
    // nodes dominate the chip, matching 1-CCD p_compute_top dispatch with zero cross-CCD traffic.
    std::size_t nonTopCount = 0;
    Ids topNodes;
    for (NodeId u = 0; u < dag.nodes.size(); ++u) {
        if (dag.nodes[u].members.empty()) continue;
        if (dag.nodes[u].eventClass == EventClass::Top) topNodes.push_back(u);
        else ++nonTopCount;
    }
    const bool pinTopToCcd0 = !topNodes.empty() && nonTopCount >= threads;

    auto hg = buildPlacementHypergraph(graph, schedule, dag, model, options, skipStateRw, pinTopToCcd0, scenAudit);
    const auto nv = hg.localToNode.size();
    if (nv < threads)
        return false;

    // Prepare per-local-vertex 4D load vectors & static costs for Stage-A Vector FM and DSU atoms.
    const bool hasScen4D = scenAudit && !scenAudit->nodeLoad4.empty();
    const std::size_t numDims = hasScen4D ? scenAudit->numDims : 1;
    std::vector<Load4> vLoad(nv);
    std::vector<uint64_t> vStatic(nv, 0);
    bool anyFast = false;
    for (std::size_t i = 0; i < nv; ++i) {
        if (dag.nodes[hg.localToNode[i]].eventClass == EventClass::FastClock) {
            anyFast = true;
            break;
        }
    }
    for (std::size_t i = 0; i < nv; ++i) {
        const NodeId u = hg.localToNode[i];
        vStatic[i] = dag.nodes[u].cost;
        if (anyFast && dag.nodes[u].eventClass != EventClass::FastClock)
            continue;
        if (hasScen4D) {
            Load4 ld{};
            for (auto m : dag.nodes[u].members)
                if (m < scenAudit->nodeLoad4.size())
                    ld.add(scenAudit->nodeLoad4[m], numDims);
            if (!ld.anyPositive(numDims))
                ld.v[0] = std::max<uint64_t>(1, dag.nodes[u].scenCost * 16);
            vLoad[i] = ld;
        } else {
            const uint64_t w = dag.nodes[u].scenCost > 0 ? dag.nodes[u].scenCost
                                                         : std::max<uint64_t>(1, dag.nodes[u].cost);
            vLoad[i].v[0] = w * 16;
        }
    }

    // Track 2B Persistent Locality: Build DSU placement equality atoms from schedule.copies
    // so cloned scalar registerReadPort(R) stays strictly co-located with write(R) and its consumer
    // (proving 0 new cross-CCD WAR edges!).
    const bool lockCopies = [&] {
        if (const auto* v = std::getenv("GRHSIM_CCD_REPCUT_LOCK"); v && v[0] == '0')
            return false;
        return schedule.cacheGroups > 1 && !schedule.copies.empty();
    }();
    std::vector<uint32_t> atomOfLocal(nv);
    std::iota(atomOfLocal.begin(), atomOfLocal.end(), 0u);
    std::size_t numAtoms = nv;
    std::size_t lockedAtoms = 0;
    if (lockCopies) {
        std::unordered_map<uint32_t, uint32_t> opToLocal;
        opToLocal.reserve(nv * 4);
        for (uint32_t i = 0; i < nv; ++i) {
            const NodeId u = hg.localToNode[i];
            for (auto m : dag.nodes[u].members)
                for (auto op : schedule.nodes[m].members)
                    opToLocal.emplace(op.index, i);
        }
        std::unordered_map<uint32_t, std::vector<uint32_t>> stateWriterLocals;
        for (std::size_t si = 0; si < schedule.states.size(); ++si) {
            if (skipStateRw && (*skipStateRw)[si]) continue;
            const auto& st = schedule.states[si];
            if (!st.declaration || st.writers.empty()) continue;
            auto& vec = stateWriterLocals[st.declaration.index];
            for (auto wn : st.writers) {
                for (auto op : schedule.nodes[wn].members) {
                    if (const auto it = opToLocal.find(op.index); it != opToLocal.end()) {
                        vec.push_back(it->second);
                        break;
                    }
                }
            }
            std::ranges::sort(vec);
            vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
        }

        std::vector<uint32_t> dsuP(nv), dsuSz(nv, 1);
        std::iota(dsuP.begin(), dsuP.end(), 0u);
        std::vector<uint64_t> dsuW(nv, 0);
        uint64_t totalW = 0;
        for (std::size_t i = 0; i < nv; ++i) {
            dsuW[i] = static_cast<uint64_t>(std::max<int32_t>(1, hg.vertexWeights[i]));
            totalW += dsuW[i];
        }
        const uint64_t maxAtomW = std::max<uint64_t>(1, totalW / (C * 8));
        auto dFind = [&](uint32_t x) {
            while (dsuP[x] != x) { dsuP[x] = dsuP[dsuP[x]]; x = dsuP[x]; }
            return x;
        };
        auto dTryUnite = [&](uint32_t a, uint32_t b) {
            a = dFind(a); b = dFind(b);
            if (a == b) return;
            if (dsuSz[a] + dsuSz[b] > 64 || dsuW[a] + dsuW[b] > maxAtomW) return;
            if (dsuSz[a] < dsuSz[b]) std::swap(a, b);
            dsuP[b] = a;
            dsuSz[a] += dsuSz[b];
            dsuW[a] += dsuW[b];
        };

        for (const auto& cp : schedule.copies) {
            if (!cp.copy) continue;
            const auto itCopy = opToLocal.find(cp.copy.index);
            if (itCopy == opToLocal.end()) continue;
            const uint32_t uLoc = itCopy->second;
            const auto kind = graph.opKind(cp.copy);
            // Unite cloned op with its compute consumers.
            for (auto res : graph.opResults(cp.copy)) {
                for (const auto& use : graph.valueUsers(res)) {
                    if (const auto itC = opToLocal.find(use.operation.index); itC != opToLocal.end())
                        dTryUnite(uLoc, itC->second);
                }
            }
            // For scalar registerReadPort clones, unite with surviving compute writers of that state!
            if (kind == dialect::grh::op::registerReadPort) {
                if (const auto decl = stateDeclaration(graph, cp.copy); decl) {
                    if (const auto itW = stateWriterLocals.find(decl.index); itW != stateWriterLocals.end()) {
                        for (uint32_t wLoc : itW->second)
                            dTryUnite(uLoc, wLoc);
                    }
                }
            }
        }

        std::vector<uint32_t> rootToAtom(nv, UINT32_MAX);
        numAtoms = 0;
        for (uint32_t i = 0; i < nv; ++i) {
            const uint32_t r = dFind(i);
            if (rootToAtom[r] == UINT32_MAX) {
                rootToAtom[r] = static_cast<uint32_t>(numAtoms++);
                if (dsuSz[r] > 1) ++lockedAtoms;
            }
            atomOfLocal[i] = rootToAtom[r];
            if (dsuSz[r] > 1)
                dag.nodes[hg.localToNode[i]].ccdLocked = true;
        }
    }

    // Phase-5 m5c: Warm-Start Static->Live Multilevel V-Cycle for C >= 4.
    // Stage 1: Partition FULL hypergraph on static-dominant weight (live + 1.60*stat) with
    //          SYNC_FLOOR=1000 -> global minimum cut AND <= 1.85x static balance right out of the box!
    // Stage 2: Run 1-2 Mt-KaHyPar multilevel V-cycles (improvePartitionHypergraphKm1) warm-started
    //          from Stage 1 using live-dominant weights (live + 0.05*stat, imbalance=0.05) -> moves
    //          whole connected hot subsystems to balance live to <= 1.08x while keeping cold modules
    //          in their balanced static CCDs AND tightening cross-CCD cut via multilevel FM/flow!
    auto solveDualConstraintCcd = [&](std::size_t numV,
                                      std::span<const std::size_t> offs,
                                      std::span<const std::uint32_t> pns,
                                      std::span<const std::int32_t> ews,
                                      std::span<const std::int32_t> liveVW,
                                      std::span<const Load4> lds,
                                      std::span<const std::uint64_t> sts)
        -> std::optional<std::vector<uint32_t>> {
        if (C < 4 || !options.multiWlBalance || !model || model->sampleCount() == 0 || numV < C * 32)
            return std::nullopt;
        if (const auto* v = std::getenv("GRHSIM_VCYCLE_DUAL"); v && v[0] == '0')
            return std::nullopt;
        const std::size_t ovDim = numDims - 1;
        uint64_t totLive = 0, totStat = 0;
        for (std::size_t a = 0; a < numV; ++a) {
            totLive += lds[a].v[ovDim];
            totStat += sts[a];
        }
        if (totLive == 0 || totStat == 0)
            return std::nullopt;

        const double seedStatFrac = [&] {
            if (const auto* v = std::getenv("GRHSIM_VCYCLE_SEED_STAT"); v && v[0] != '\0')
                return std::clamp(std::strtod(v, nullptr), 0.1, 20.0);
            return 2.5;
        }();
        const double vcStatFrac = [&] {
            if (const auto* v = std::getenv("GRHSIM_VCYCLE_LIVE_STAT"); v && v[0] != '\0')
                return std::clamp(std::strtod(v, nullptr), 0.0, 2.0);
            return 0.15;
        }();
        const std::size_t nVcyc = [&] {
            if (const auto* v = std::getenv("GRHSIM_VCYCLE_NUM"); v && v[0] != '\0')
                return std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 1, 6);
            return std::size_t{1};
        }();

        const double sScale = seedStatFrac * static_cast<double>(totLive) / static_cast<double>(totStat);
        const double lScale = vcStatFrac * static_cast<double>(totLive) / static_cast<double>(totStat);
        std::vector<uint64_t> seedRawW(numV, 1), liveRawW(numV, 1);
        for (std::size_t a = 0; a < numV; ++a) {
            seedRawW[a] = std::max<uint64_t>(
                1, lds[a].v[ovDim] + static_cast<uint64_t>(std::llround(static_cast<double>(sts[a]) * sScale)));
            liveRawW[a] = std::max<uint64_t>(
                1, lds[a].v[ovDim] + static_cast<uint64_t>(std::llround(static_cast<double>(sts[a]) * lScale)));
        }
        const auto seedVW = quantizePositiveWeights(seedRawW, uint64_t{1} << 29);
        const auto vcLiveVW = quantizePositiveWeights(liveRawW, uint64_t{1} << 29);

        std::string dualErr;
        auto seedOpt = partitionHypergraphKm1Impl(
            numV, offs, pns, ews, seedVW,
            C, options.ccdImbalance, /*seed=*/0, options.solverThreads, dualErr);
        if (!seedOpt)
            return std::nullopt;
        auto seedCcd = std::move(*seedOpt);

        auto vcOpt = improvePartitionHypergraphKm1(
            numV, offs, pns, ews, vcLiveVW, seedCcd,
            C, /*imbalance=*/0.06, nVcyc, /*seed=*/0, options.solverThreads, dualErr);
        if (!vcOpt) {
            if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1')
                std::fprintf(stderr, "[mtask-dbg-vcycle-dual-fail] err=%s\n", dualErr.c_str());
            return std::nullopt;
        }
        auto vcCcd = std::move(*vcOpt);

        // Light 4D polish (+5.0% KM1 cap; static ratio is already <= 1.9x from Stage 1!).
        VectorBalanceConfig polCfg;
        polCfg.targetRatio = std::max(options.ccdRatioPrepack, 1.12);
        polCfg.maxStaticRatio = 2.00;
        polCfg.maxKm1Growth = 1.05;
        polCfg.maxPasses = 12;
        const auto polStats = refineCcdBalance4D(
            numV, C, offs, pns, ews, lds, numDims, sts, vcCcd, polCfg);

        if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
            std::vector<uint64_t> sSt(C, 0);
            for (std::size_t a = 0; a < numV; ++a) sSt[seedCcd[a]] += sts[a];
            const uint64_t sMin = *std::ranges::min_element(sSt), sMax = *std::ranges::max_element(sSt);
            const double seedStatR = sMin > 0 ? static_cast<double>(sMax) / static_cast<double>(sMin) : 0.0;
            std::fprintf(stderr,
                         "[mtask-dbg-vcycle-dual] seedStat=%.2f(r=%.3f) vcStat=%.2f nVc=%zu km1=%lld->%lld stat=%.3f->%.3f before=[",
                         seedStatFrac, seedStatR, vcStatFrac, nVcyc,
                         static_cast<long long>(polStats.km1Before),
                         static_cast<long long>(polStats.km1After),
                         polStats.staticRatioBefore, polStats.staticRatioAfter);
            for (std::size_t d = 0; d < polStats.numDims; ++d)
                std::fprintf(stderr, "%s%.3f", d ? "," : "", polStats.ratiosBefore[d]);
            std::fprintf(stderr, "] after=[");
            for (std::size_t d = 0; d < polStats.numDims; ++d)
                std::fprintf(stderr, "%s%.3f", d ? "," : "", polStats.ratiosAfter[d]);
            std::fprintf(stderr, "] moves=%zu swaps=%zu cones=%zu status=%s\n",
                         polStats.moves, polStats.swaps, polStats.coneMoves,
                         polStats.status == BalanceStatus::Certified ? "Certified" : "BalanceUnmet");
        }
        (void)liveVW;
        return vcCcd;
    };

    std::string err;
    std::vector<uint32_t> ccdOfLocal;
    if (numAtoms < nv && numAtoms >= C) {
        // Solve CCD KM1 + Stage-A 4D Vector FM on the DSU Quotient Atom Hypergraph!
        std::vector<uint64_t> atomRawW(numAtoms, 0);
        std::vector<Load4> atomLoad(numAtoms);
        std::vector<uint64_t> atomStatic(numAtoms, 0);
        for (std::size_t i = 0; i < nv; ++i) {
            const uint32_t a = atomOfLocal[i];
            atomRawW[a] += static_cast<uint64_t>(std::max<int32_t>(1, hg.vertexWeights[i]));
            atomLoad[a].add(vLoad[i], numDims);
            atomStatic[a] += vStatic[i];
        }
        const auto atomVW = quantizePositiveWeights(atomRawW, uint64_t{1} << 29);
        std::vector<RawNet> atomNets;
        atomNets.reserve(hg.edgeWeights.size());
        std::vector<uint32_t> tmpPins;
        for (std::size_t e = 0; e < hg.edgeWeights.size(); ++e) {
            tmpPins.clear();
            for (std::size_t p = hg.offsets[e]; p < hg.offsets[e + 1]; ++p)
                tmpPins.push_back(atomOfLocal[hg.pins[p]]);
            std::ranges::sort(tmpPins);
            tmpPins.erase(std::unique(tmpPins.begin(), tmpPins.end()), tmpPins.end());
            if (tmpPins.size() >= 2)
                atomNets.push_back({tmpPins, static_cast<uint64_t>(std::max<int32_t>(1, hg.edgeWeights[e]))});
        }
        std::ranges::sort(atomNets, [](const RawNet& a, const RawNet& b) { return a.pins < b.pins; });
        std::vector<std::size_t> atomOffsets{0};
        std::vector<uint32_t> atomPins;
        std::vector<uint64_t> atomMergedW;
        for (std::size_t i = 0; i < atomNets.size();) {
            uint64_t ws = atomNets[i].weight;
            std::size_t j = i + 1;
            while (j < atomNets.size() && atomNets[j].pins == atomNets[i].pins) {
                ws = std::min<uint64_t>(uint64_t{1} << 40, ws + atomNets[j].weight);
                ++j;
            }
            atomPins.insert(atomPins.end(), atomNets[i].pins.begin(), atomNets[i].pins.end());
            atomOffsets.push_back(atomPins.size());
            atomMergedW.push_back(ws);
            i = j;
        }
        const auto atomEW = quantizePositiveWeights(atomMergedW, uint64_t{1} << 29);

        std::vector<uint32_t> ccdOfAtom;
        if (auto dualOpt = solveDualConstraintCcd(numAtoms, atomOffsets, atomPins, atomEW, atomVW, atomLoad, atomStatic)) {
            ccdOfAtom = std::move(*dualOpt);
        } else {
            auto ccdAtomOpt = partitionHypergraphKm1Impl(
                numAtoms, atomOffsets, atomPins, atomEW, atomVW,
                C, options.ccdImbalance, /*seed=*/0, options.solverThreads, err);
            if (!ccdAtomOpt)
                return false;
            ccdOfAtom = std::move(*ccdAtomOpt);
            if (options.multiWlBalance && C >= 2 && numAtoms >= C) {
                VectorBalanceConfig vbCfg;
                vbCfg.targetRatio = C >= 4 ? std::max(options.ccdRatioPrepack, 1.12) : options.ccdRatioPrepack;
                vbCfg.maxStaticRatio = 2.25;
                vbCfg.maxKm1Growth = 1.09;
                vbCfg.maxPasses = 16;
                const auto vbStats = refineCcdBalance4D(
                    numAtoms, C, atomOffsets, atomPins, atomEW,
                    atomLoad, numDims, atomStatic, ccdOfAtom, vbCfg);
                if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
                    const double km1Pct = vbStats.km1Before > 0
                        ? 100.0 * static_cast<double>(vbStats.km1After - vbStats.km1Before) /
                              static_cast<double>(vbStats.km1Before)
                        : 0.0;
                    std::fprintf(stderr,
                                 "[mtask-dbg-4d-balance] stage=pre_coarsen_atoms(%zu/%zu,locked=%zu) dims=%zu moves=%zu swaps=%zu cones=%zu km1=%lld->%lld (%+.2f%%) stat=%.3f->%.3f status=%s before=[",
                                 numAtoms, nv, lockedAtoms, vbStats.numDims, vbStats.moves, vbStats.swaps, vbStats.coneMoves,
                                 static_cast<long long>(vbStats.km1Before),
                                 static_cast<long long>(vbStats.km1After), km1Pct,
                                 vbStats.staticRatioBefore, vbStats.staticRatioAfter,
                                 vbStats.status == BalanceStatus::Certified ? "Certified"
                                     : (vbStats.status == BalanceStatus::BalanceUnmet ? "BalanceUnmet" : "Trivial"));
                    for (std::size_t d = 0; d < vbStats.numDims; ++d)
                        std::fprintf(stderr, "%s%.3f", d ? "," : "", vbStats.ratiosBefore[d]);
                    std::fprintf(stderr, "] after=[");
                    for (std::size_t d = 0; d < vbStats.numDims; ++d)
                        std::fprintf(stderr, "%s%.3f", d ? "," : "", vbStats.ratiosAfter[d]);
                    std::fprintf(stderr, "]\n");
                }
            }
        }
        ccdOfLocal.resize(nv, 0);
        for (std::size_t i = 0; i < nv; ++i)
            ccdOfLocal[i] = ccdOfAtom[atomOfLocal[i]];
    } else {
        if (auto dualOpt = solveDualConstraintCcd(nv, hg.offsets, hg.pins, hg.edgeWeights, hg.vertexWeights, vLoad, vStatic)) {
            ccdOfLocal = std::move(*dualOpt);
        } else {
            auto ccdOpt = partitionHypergraphKm1Impl(
                nv, hg.offsets, hg.pins, hg.edgeWeights, hg.vertexWeights,
                C, options.ccdImbalance, /*seed=*/0, options.solverThreads, err);
            if (!ccdOpt)
                return false;
            ccdOfLocal = std::move(*ccdOpt);

            // Phase-4 P4.1 Stage-A: Pre-Coarsening 4D Multi-Workload Vector FM CCD Balance Refinement
            // on the supernode hypergraph before intra-CCD core partitioning (drives all workloads <= 1.10x).
            if (options.multiWlBalance && C >= 2 && nv >= C) {
                VectorBalanceConfig vbCfg;
                vbCfg.targetRatio = C >= 4 ? std::max(options.ccdRatioPrepack, 1.12) : options.ccdRatioPrepack;
                vbCfg.maxStaticRatio = 2.25;
                vbCfg.maxKm1Growth = 1.09;
                vbCfg.maxPasses = 16;
                const auto vbStats = refineCcdBalance4D(
                    nv, C, hg.offsets, hg.pins, hg.edgeWeights,
                    vLoad, numDims, vStatic, ccdOfLocal, vbCfg);
                if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
                    const double km1Pct = vbStats.km1Before > 0
                        ? 100.0 * static_cast<double>(vbStats.km1After - vbStats.km1Before) /
                              static_cast<double>(vbStats.km1Before)
                        : 0.0;
                    std::fprintf(stderr,
                                 "[mtask-dbg-4d-balance] stage=pre_coarsen dims=%zu moves=%zu swaps=%zu cones=%zu km1=%lld->%lld (%+.2f%%) stat=%.3f->%.3f status=%s before=[",
                                 vbStats.numDims, vbStats.moves, vbStats.swaps, vbStats.coneMoves,
                                 static_cast<long long>(vbStats.km1Before),
                                 static_cast<long long>(vbStats.km1After), km1Pct,
                                 vbStats.staticRatioBefore, vbStats.staticRatioAfter,
                                 vbStats.status == BalanceStatus::Certified ? "Certified"
                                     : (vbStats.status == BalanceStatus::BalanceUnmet ? "BalanceUnmet" : "Trivial"));
                    for (std::size_t d = 0; d < vbStats.numDims; ++d)
                        std::fprintf(stderr, "%s%.3f", d ? "," : "", vbStats.ratiosBefore[d]);
                    std::fprintf(stderr, "] after=[");
                    for (std::size_t d = 0; d < vbStats.numDims; ++d)
                        std::fprintf(stderr, "%s%.3f", d ? "," : "", vbStats.ratiosAfter[d]);
                    std::fprintf(stderr, "]\n");
                }
            }
        }
    }

    // Phase-5 P5C.3: Live K=2 Warm-Start Mt-KaHyPar V-Cycle Loop with Module A's HotModeFeedback!
    // Uses Iter-1 CCDs to compute provisional DirectFastPure mode weights & plainStore net deletions,
    // runs community-seeded Mt-KaHyPar V-cycles (improvePartitionHypergraphKm1) + Stage-A 4D Vector FM
    // on damped mode-conditioned weights, and transactionally retains the better partition!
    if (options.jointCooptIters >= 2 && options.multiWlBalance && model && model->sampleCount() > 0 &&
        C >= 2 && nv >= threads && dag.nodes.size() == schedule.nodes.size()) {
        const std::size_t nOrig = schedule.nodes.size();
        std::vector<uint32_t> origCcd(nOrig, 0);
        for (std::size_t i = 0; i < nv; ++i)
            origCcd[hg.localToNode[i]] = ccdOfLocal[i];

        std::vector<guide::ModelHotNodeDesc> nodeDescs(nOrig);
        for (std::size_t u = 0; u < nOrig; ++u) {
            const auto& nd = schedule.nodes[u];
            auto& d = nodeDescs[u];
            d.staticCost = dag.nodes[u].cost;
            d.members = nd.members;
            const bool hasDecode = nd.decodeFamily.has_value() || !nd.decodeFamilies.empty();
            bool pureD1D5 = !hasDecode && !nd.members.empty();
            bool hasExt = false;
            for (auto op : nd.members) {
                const auto k = graph.opKind(op);
                if (isWrite(k) || dialect::grhsim::isWriter(k) ||
                    k == dialect::grhsim::op::dpicCall || k == dialect::grhsim::op::systemTask ||
                    k == dialect::grh::op::dpicCall || k == dialect::grh::op::systemTask ||
                    k == dialect::grhsim::op::systemFunction || k == simplify::fixedPoint) {
                    pureD1D5 = false;
                    if (k == dialect::grhsim::op::dpicCall || k == dialect::grhsim::op::systemTask ||
                        k == dialect::grh::op::dpicCall || k == dialect::grh::op::systemTask ||
                        k == dialect::grhsim::op::systemFunction)
                        hasExt = true;
                }
            }
            d.pureCombinational = pureD1D5;
            d.hasExternalEffect = hasExt;
            const bool singleGate = nd.snEvent && nd.snEvent->kind == EventKind::Gate &&
                                    nd.snEvent->detectors.size() == 1;
            d.singleEventDomain = singleGate;
            if (pureD1D5) d.semanticFlags |= guide::kHotPureD1D5;
            if (singleGate) d.semanticFlags |= guide::kHotDominantOnlyGate;
        }
        std::vector<guide::ModelHotEdgeDesc> edgeDescs;
        edgeDescs.reserve(schedule.boundaries.size());
        for (const auto& row : schedule.boundaries) {
            guide::ModelHotEdgeDesc ed;
            ed.producerNode = row.producer < nOrig ? static_cast<uint32_t>(row.producer) : 0u;
            ed.producerCcdId = row.producer < nOrig ? origCcd[row.producer] : 0u;
            ed.boundaryValue = row.value;
            ed.plainStoreEligible = !row.event && !row.output && !row.nba;
            uint64_t remMask = 0;
            for (auto v : row.consumers) {
                if (v >= nOrig) continue;
                ed.consumerNodes.push_back(static_cast<uint32_t>(v));
                const uint32_t cc = origCcd[v];
                ed.consumerCcdIds.push_back(cc);
                if (cc != ed.producerCcdId && cc < 64)
                    remMask |= (uint64_t{1} << cc);
            }
            ed.remoteCcds = static_cast<uint32_t>(std::popcount(remMask));
            edgeDescs.push_back(std::move(ed));
        }

        guide::HotPlanBuildOptions fbOpts;
        fbOpts.workerThreads = static_cast<uint32_t>(threads);
        fbOpts.cacheGroups = static_cast<uint32_t>(C);
        fbOpts.minDirectActProb = 0.0; // Defer to Model's topology-calibrated floor (0.48 on 64T, 0.25 on 16T).
        fbOpts.feedbackDampingAlpha = options.jointDamping;
        const auto hotFb = guide::buildSeedHotFeedback(*model, nodeDescs, edgeDescs, fbOpts);

        std::size_t fbDirect = 0, fbPlain = 0;
        for (const auto& nf : hotFb.nodes)
            if (nf.execMode == cost::ExecutionMode::DirectFastPure) ++fbDirect;
        for (const auto& bf : hotFb.boundaries)
            if (bf.plainStore != 0) ++fbPlain;

        // Phase-6 m6b: On C >= 4, propagate exact DirectFastPure unconditional execution cost into
        // scenAudit->nodeLoad4 so post-coarsen refineTaskCcdCut4D balances true (EventDriven +
        // DirectFastPure) silicon work across all 8 CCDs even when the K=2 V-cycle is rejected!
        if (C >= 4 && fbDirect > 0 && scenAudit && scenAudit->nodeLoad4.size() == nOrig) {
            for (std::size_t u = 0; u < nOrig; ++u) {
                if (u >= hotFb.nodes.size() || hotFb.nodes[u].execMode != cost::ExecutionMode::DirectFastPure)
                    continue;
                const auto& nf = hotFb.nodes[u];
                for (std::size_t d = 0; d < numDims; ++d) {
                    const double fbVal = (d < 3 && d < hotFb.workloadCount && nf.workloadMeanTicks[d] > 0.0)
                        ? nf.workloadMeanTicks[d]
                        : nf.modeMeanTicks;
                    const uint64_t df16 = std::max<uint64_t>(
                        1, static_cast<uint64_t>(std::llround(std::clamp(fbVal, 0.0625, 65536.0) * 16.0)));
                    if (df16 > scenAudit->nodeLoad4[u].v[d])
                        scenAudit->nodeLoad4[u].v[d] = df16;
                }
            }
        }

        if (fbDirect > 0 || fbPlain > 0) {
            const double alpha = std::clamp(options.jointDamping, 0.1, 0.9);
            auto hg2 = buildPlacementHypergraph(
                graph, schedule, dag, model, options, skipStateRw, pinTopToCcd0,
                scenAudit, &hotFb, alpha);
            if (hg2.localToNode.size() == nv) {
                std::vector<Load4> vLoad2 = vLoad;
                for (std::size_t i = 0; i < nv; ++i) {
                    const NodeId u = hg2.localToNode[i];
                    if (anyFast && dag.nodes[u].eventClass != EventClass::FastClock)
                        continue;
                    if (u < hotFb.nodes.size() && hotFb.nodes[u].execMode == cost::ExecutionMode::DirectFastPure) {
                        const auto& nf = hotFb.nodes[u];
                        for (std::size_t d = 0; d < numDims; ++d) {
                            const double fbVal = (d < 3 && d < hotFb.workloadCount && nf.workloadMeanTicks[d] > 0.0)
                                ? nf.workloadMeanTicks[d]
                                : nf.modeMeanTicks;
                            const double damped = (1.0 - alpha) * static_cast<double>(vLoad[i].v[d]) +
                                                  alpha * std::clamp(fbVal, 0.0625, 65536.0) * 16.0;
                            vLoad2[i].v[d] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(damped)));
                        }
                    }
                }

                auto evalPart2 = [&](std::span<const uint32_t> partVec,
                                     std::span<const std::size_t> offs,
                                     std::span<const uint32_t> pns,
                                     std::span<const int32_t> ews,
                                     std::span<const Load4> lds) -> std::pair<int64_t, double> {
                    int64_t km1 = 0;
                    std::vector<uint8_t> seen(C, 0);
                    for (std::size_t e = 0; e < ews.size(); ++e) {
                        std::size_t sp = 0;
                        for (std::size_t p = offs[e]; p < offs[e + 1]; ++p) {
                            const uint32_t c = partVec[pns[p]];
                            if (!seen[c]) { seen[c] = 1; ++sp; }
                        }
                        for (std::size_t p = offs[e]; p < offs[e + 1]; ++p)
                            seen[partVec[pns[p]]] = 0;
                        if (sp > 1)
                            km1 += static_cast<int64_t>(sp - 1) * static_cast<int64_t>(ews[e]);
                    }
                    std::vector<Load4> cl(C);
                    for (std::size_t i = 0; i < partVec.size(); ++i)
                        cl[partVec[i]].add(lds[i], numDims);
                    double maxR = 1.0;
                    for (std::size_t d = 0; d < numDims; ++d) {
                        uint64_t lo = UINT64_MAX, hi = 0;
                        for (std::size_t c = 0; c < C; ++c) {
                            lo = std::min(lo, cl[c].v[d]);
                            hi = std::max(hi, cl[c].v[d]);
                        }
                        if (hi > 0)
                            maxR = std::max(maxR, lo > 0 ? static_cast<double>(hi) / static_cast<double>(lo) : 1e6);
                    }
                    return {km1, maxR};
                };

                std::vector<uint32_t> initAtom(numAtoms, 0);
                for (std::size_t i = 0; i < nv; ++i)
                    initAtom[atomOfLocal[i]] = ccdOfLocal[i];

                std::vector<uint64_t> aRawW2(numAtoms, 0), aStat2(numAtoms, 0);
                std::vector<Load4> aLoad2(numAtoms);
                for (std::size_t i = 0; i < nv; ++i) {
                    const uint32_t a = atomOfLocal[i];
                    aRawW2[a] += static_cast<uint64_t>(std::max<int32_t>(1, hg2.vertexWeights[i]));
                    aLoad2[a].add(vLoad2[i], numDims);
                    aStat2[a] += vStatic[i];
                }
                const auto aVW2 = quantizePositiveWeights(aRawW2, uint64_t{1} << 29);
                std::vector<RawNet> aNets2;
                aNets2.reserve(hg2.edgeWeights.size());
                std::vector<uint32_t> tmpP2;
                for (std::size_t e = 0; e < hg2.edgeWeights.size(); ++e) {
                    tmpP2.clear();
                    for (std::size_t p = hg2.offsets[e]; p < hg2.offsets[e + 1]; ++p)
                        tmpP2.push_back(atomOfLocal[hg2.pins[p]]);
                    std::ranges::sort(tmpP2);
                    tmpP2.erase(std::unique(tmpP2.begin(), tmpP2.end()), tmpP2.end());
                    if (tmpP2.size() >= 2)
                        aNets2.push_back({tmpP2, static_cast<uint64_t>(std::max<int32_t>(1, hg2.edgeWeights[e]))});
                }
                std::ranges::sort(aNets2, [](const RawNet& a, const RawNet& b) { return a.pins < b.pins; });
                std::vector<std::size_t> aOff2{0};
                std::vector<uint32_t> aPin2;
                std::vector<uint64_t> aMW2;
                for (std::size_t i = 0; i < aNets2.size();) {
                    uint64_t ws = aNets2[i].weight;
                    std::size_t j = i + 1;
                    while (j < aNets2.size() && aNets2[j].pins == aNets2[i].pins) {
                        ws = std::min<uint64_t>(uint64_t{1} << 40, ws + aNets2[j].weight);
                        ++j;
                    }
                    aPin2.insert(aPin2.end(), aNets2[i].pins.begin(), aNets2[i].pins.end());
                    aOff2.push_back(aPin2.size());
                    aMW2.push_back(ws);
                    i = j;
                }
                const auto aEW2 = quantizePositiveWeights(aMW2, uint64_t{1} << 29);
                const auto [km1_1, maxR1] = evalPart2(initAtom, aOff2, aPin2, aEW2, aLoad2);

                std::string vcErr;
                const double vcImb = std::max(options.ccdImbalance, 0.06);
                if (auto vcOpt = improvePartitionHypergraphKm1(
                        numAtoms, aOff2, aPin2, aEW2, aVW2, initAtom,
                        C, vcImb, options.jointVcycles, /*seed=*/0, options.solverThreads, vcErr)) {
                    auto candAtom = std::move(*vcOpt);
                    VectorBalanceConfig vbCfg2;
                    vbCfg2.targetRatio = options.ccdRatioPrepack;
                    vbCfg2.maxStaticRatio = 1.95;
                    vbCfg2.maxKm1Growth = 1.05;
                    vbCfg2.maxPasses = 16;
                    refineCcdBalance4D(numAtoms, C, aOff2, aPin2, aEW2, aLoad2, numDims, aStat2, candAtom, vbCfg2);
                    const auto [km1_2, maxR2] = evalPart2(candAtom, aOff2, aPin2, aEW2, aLoad2);
                    const bool km1Safe = (km1_2 <= km1_1 + std::max<int64_t>(1, km1_1 * 3 / 100));
                    const bool accept2 = km1Safe &&
                                         (maxR2 <= std::max(options.ccdRatioMax, maxR1 + 0.01)) &&
                                         (km1_2 < km1_1 || maxR2 + 0.01 < maxR1);
                    if (accept2) {
                        for (std::size_t i = 0; i < nv; ++i)
                            ccdOfLocal[i] = candAtom[atomOfLocal[i]];
                        hg = std::move(hg2);
                    }
                    if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
                        std::fprintf(stderr,
                                     "[mtask-dbg-vcycle] direct=%zu plainStore=%zu km1=%lld->%lld maxR=%.3f->%.3f accepted=%d\n",
                                     fbDirect, fbPlain, static_cast<long long>(km1_1), static_cast<long long>(km1_2),
                                     maxR1, maxR2, accept2 ? 1 : 0);
                    }
                } else if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
                    std::fprintf(stderr, "[mtask-dbg-vcycle-fail] direct=%zu plainStore=%zu err=%s\n",
                                 fbDirect, fbPlain, vcErr.c_str());
                }
            }
        }
    }

    // Single streaming pass to build per-CCD restricted hypergraphs.
    std::vector<std::vector<uint32_t>> ccdVertices(C);
    std::vector<uint32_t> localToSub(nv, UINT32_MAX);
    std::vector<std::vector<int32_t>> subVertexWeights(C);
    for (uint32_t v = 0; v < nv; ++v) {
        const auto d = ccdOfLocal[v];
        localToSub[v] = static_cast<uint32_t>(ccdVertices[d].size());
        ccdVertices[d].push_back(v);
        subVertexWeights[d].push_back(hg.vertexWeights[v]);
    }

    std::vector<std::vector<std::size_t>> subOffsets(C, std::vector<std::size_t>{0});
    std::vector<std::vector<uint32_t>> subPins(C);
    std::vector<std::vector<int32_t>> subEdgeWeights(C);
    std::vector<std::vector<uint32_t>> tmpPins(C);
    std::vector<uint32_t> touched;
    touched.reserve(C);
    std::vector<uint8_t> seenCcd(C, 0);

    const auto numEdges = hg.edgeWeights.size();
    for (std::size_t e = 0; e < numEdges; ++e) {
        touched.clear();
        for (std::size_t p = hg.offsets[e]; p < hg.offsets[e + 1]; ++p) {
            const auto v = hg.pins[p];
            const auto d = ccdOfLocal[v];
            if (!seenCcd[d]) {
                seenCcd[d] = 1;
                touched.push_back(d);
            }
            tmpPins[d].push_back(localToSub[v]);
        }
        for (auto d : touched) {
            seenCcd[d] = 0;
            if (tmpPins[d].size() >= 2) {
                subPins[d].insert(subPins[d].end(), tmpPins[d].begin(), tmpPins[d].end());
                subOffsets[d].push_back(subPins[d].size());
                subEdgeWeights[d].push_back(hg.edgeWeights[e]);
            }
            tmpPins[d].clear();
        }
    }

    // Solve intra-CCD B-way partition independently for each CCD.
    // Cap any mega-node's intra-CCD placement weight at 50% of one core + blend 25% static cost
    // so no single heavy node (e.g. guarded systemTask) starves its home core to <15 tasks!
    for (std::size_t d = 0; d < C; ++d) {
        const auto subN = ccdVertices[d].size();
        if (subN == 0)
            continue;
        std::vector<uint32_t> localCore;
        if (B > 1 && subN >= B) {
            uint64_t subLiveSum = 0, subStatSum = 0;
            for (std::size_t i = 0; i < subN; ++i) {
                subLiveSum += static_cast<uint64_t>(std::max<int32_t>(1, subVertexWeights[d][i]));
                subStatSum += vStatic[ccdVertices[d][i]];
            }
            const uint64_t coreCap = std::max<uint64_t>(1, subLiveSum / (B * 2));
            const double subStatScale = (subLiveSum > 0 && subStatSum > 0)
                ? (0.25 * static_cast<double>(subLiveSum) / static_cast<double>(subStatSum))
                : 0.0;
            std::vector<uint64_t> subRawW(subN, 1);
            for (std::size_t i = 0; i < subN; ++i) {
                const uint64_t lv = std::min<uint64_t>(
                    coreCap, static_cast<uint64_t>(std::max<int32_t>(1, subVertexWeights[d][i])));
                const uint64_t st = static_cast<uint64_t>(
                    std::llround(static_cast<double>(vStatic[ccdVertices[d][i]]) * subStatScale));
                subRawW[i] = std::max<uint64_t>(1, lv + st);
            }
            const auto subBalancedVW = quantizePositiveWeights(subRawW, uint64_t{1} << 29);
            auto coreOpt = partitionHypergraphKm1Impl(
                subN, subOffsets[d], subPins[d], subEdgeWeights[d], subBalancedVW,
                B, options.coreImbalance, /*seed=*/0, options.solverThreads, err);
            if (!coreOpt)
                return false;
            localCore = std::move(*coreOpt);
        } else {
            localCore.resize(subN);
            for (std::size_t i = 0; i < subN; ++i)
                localCore[i] = static_cast<uint32_t>(i % B);
        }
        for (std::size_t i = 0; i < subN; ++i) {
            const auto u = hg.localToNode[ccdVertices[d][i]];
            dag.nodes[u].ccd = d;
            dag.nodes[u].part = d * B + localCore[i];
        }
    }
    if (pinTopToCcd0) {
        // Pack all Top supernodes onto CCD 0 (same part=0 so coarsen() collapses ~2.2k tiny Top
        // boxes into ~32-56 pure-Top MTasks while topCap keeps heavy DPI boxes separate for
        // parallel 8-core dispatch in planMTasks where home=0 for EventClass::Top).
        for (auto u : topNodes) {
            dag.nodes[u].ccd = 0;
            dag.nodes[u].part = 0;
        }
    }
    dag.outgoing.clear();
    return true;
}

// Fast CCD-level-only KM1 placement (1 Mt-KaHyPar call instead of 1+C) for Round-1 HotXc-WAR scoring.
bool placeCcdOnlyKm1(const Graph& graph, const Schedule& schedule, Dag& dag,
                     std::size_t threads, const guide::Model* model,
                     const MTaskPlanOptions& options,
                     const std::vector<bool>* skipStateRw = nullptr) {
    if (!hasMtKaHyPar())
        return false;
    const auto B = options.coresPerCcd;
    const auto C = threads / B;
    if (C < 2 || C * B != threads)
        return false;
    std::size_t nonTopCount = 0;
    Ids topNodes;
    for (NodeId u = 0; u < dag.nodes.size(); ++u) {
        if (dag.nodes[u].members.empty()) continue;
        if (dag.nodes[u].eventClass == EventClass::Top) topNodes.push_back(u);
        else ++nonTopCount;
    }
    const bool pinTopToCcd0 = !topNodes.empty() && nonTopCount >= threads;
    auto hg = buildPlacementHypergraph(graph, schedule, dag, model, options, skipStateRw, pinTopToCcd0);
    const auto nv = hg.localToNode.size();
    if (nv < C)
        return false;
    std::string err;
    auto ccdOpt = partitionHypergraphKm1Impl(
        nv, hg.offsets, hg.pins, hg.edgeWeights, hg.vertexWeights,
        C, options.ccdImbalance, /*seed=*/0, options.solverThreads, err);
    if (!ccdOpt)
        return false;
    const auto& ccdOfLocal = *ccdOpt;
    for (std::size_t v = 0; v < nv; ++v) {
        const auto u = hg.localToNode[v];
        dag.nodes[u].ccd = ccdOfLocal[v];
        dag.nodes[u].part = ccdOfLocal[v] * B;
    }
    if (pinTopToCcd0) {
        for (auto u : topNodes) {
            dag.nodes[u].ccd = 0;
            dag.nodes[u].part = 0;
        }
    }
    return true;
}

void splitWideTasksHierarchical(const Graph& graph, const Schedule& schedule, Dag& dag,
                                const std::vector<uint64_t>& costs,
                                const std::vector<uint64_t>& optCosts,
                                const std::vector<uint64_t>& scenCosts, uint64_t total) {
    const auto threads = schedule.simThreads;
    const auto wide = [&](NodeId task) {
        const auto& item = dag.nodes[task];
        return item.members.size() > 1 && item.cost >= total / (48 * threads) &&
               item.pred.size() >= threads && item.succ.size() >= threads;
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
            group.ccd = item.ccd;
            group.eventClass = item.eventClass;
            group.hasWrite = item.hasWrite;
            group.coldSystemTask = item.coldSystemTask;
            group.criticalComb = item.criticalComb;
            group.ccdLocked = item.ccdLocked;
            group.cost += costs[member];
            group.optCost += optCosts[member];
            group.scenCost += scenCosts[member];
            group.members.push_back(member);
        }
    }
    visitEdges(graph, schedule, [](NodeId) { return true; }, [&](NodeId source, NodeId dest, std::size_t) {
        if (owner[source] != owner[dest]) next[owner[source]].succ.push_back(owner[dest]);
    });
    dag.nodes.swap(next);
    dag.rebuild();
}

ScenarioBaseWeights buildScenarioBaseWeights(const Graph& graph, const Schedule& schedule,
                                             const guide::Model* model) {
    ScenarioBaseWeights out;
    if (!model || model->scenarioCount() < 2)
        return out;
    // W5.1 P0.21 + Phase-4 P4.1: Use ALL K scenarios (up to 96) with canonical workload
    // weights q_r and build canonical 4D fixed-point (1/16-tick) per-workload load vectors.
    const std::size_t K = model->scenarioCount();
    const std::size_t N = schedule.nodes.size();
    out.K = K;
    out.numOrig = N;
    out.dur.assign(N * K, 1);
    out.weights.assign(K, 1.0 / static_cast<double>(K));
    const auto rawWeights = model->scenarioWorkloadWeights();
    if (rawWeights.size() == K) {
        double sumW = 0.0;
        for (std::size_t r = 0; r < K; ++r)
            if (std::isfinite(rawWeights[r]) && rawWeights[r] > 0.0)
                sumW += rawWeights[r];
        if (sumW > 0.0) {
            for (std::size_t r = 0; r < K; ++r)
                out.weights[r] = (std::isfinite(rawWeights[r]) && rawWeights[r] > 0.0)
                    ? (rawWeights[r] / sumW) : 0.0;
        }
    }
    const auto wls = model->scenarioWorkloads();
    std::unordered_map<std::string, uint32_t> wlMap;
    out.wlOf.assign(K, 0);
    for (std::size_t r = 0; r < K; ++r) {
        const std::string& name = r < wls.size() ? wls[r] : std::string("default");
        auto [it, fresh] = wlMap.emplace(name, static_cast<uint32_t>(wlMap.size()));
        out.wlOf[r] = it->second;
    }
    out.numWl = std::max<std::size_t>(1, wlMap.size());
    out.wlWeightSum.assign(out.numWl, 0.0);
    for (std::size_t r = 0; r < K; ++r)
        out.wlWeightSum[out.wlOf[r]] += out.weights[r];
    const std::size_t activeWl = std::min<std::size_t>(out.numWl, 3);
    out.numDims = (activeWl >= 2) ? (activeWl + 1) : 1;
    out.nodeLoad4.resize(N);

    const std::size_t modelWlCount = model->workloadCount();
    const auto modelWlWeights = model->workloadWeights();
    std::vector<uint64_t> tmp(K);
    std::array<double, 4> wlAccum{};
    for (NodeId u = 0; u < N; ++u) {
        const uint64_t sc = computeNodeCost(graph, schedule.nodes[u]);
        const uint64_t maxSane = std::max<uint64_t>(sc * 8, 65536);
        bool isColdSys = false;
        if (schedule.nodes[u].kind == NodeKind::Call) {
            for (auto op : schedule.nodes[u].members) {
                if (graph.opKind(op) == dialect::grhsim::op::systemTask) {
                    isColdSys = true;
                    break;
                }
            }
        }
        const uint64_t capSys = isColdSys
            ? std::clamp<uint64_t>(model->calibratedNodeWeight(sc, schedule.nodes[u].members), 1, maxSane)
            : maxSane;
        model->nodeScenarioWeights(sc, schedule.nodes[u].members, tmp);
        wlAccum.fill(0.0);
        double overallMean = 0.0;
        for (std::size_t r = 0; r < K; ++r) {
            // Phase-5 P5C.3: Preserve 0 for dead supernodes (do NOT clamp every dead node to 1 full tick!).
            const uint64_t w = std::min<uint64_t>(tmp[r], capSys);
            const uint32_t dVal = static_cast<uint32_t>(std::min<uint64_t>(w, UINT32_MAX / 4));
            out.dur[static_cast<std::size_t>(u) * K + r] = dVal;
            const double qd = out.weights[r] * static_cast<double>(dVal);
            overallMean += qd;
            if (out.wlOf[r] < activeWl)
                wlAccum[out.wlOf[r]] += qd;
        }
        Load4 ld{};
        // Populate Load4 directly from double-precision nodeWorkloadMeanTicks() in 1/16-tick units
        // so P5A's 0.125-tick dead-node floor stays exact (2 sixteenths instead of 16 sixteenths!).
        if (modelWlCount >= 2 && activeWl >= 2) {
            const auto wlMeans = model->nodeWorkloadMeanTicks(sc, schedule.nodes[u].members);
            double meanM = 0.0, wSumM = 0.0;
            const std::size_t copyWl = std::min<std::size_t>(activeWl, modelWlCount);
            for (std::size_t w = 0; w < copyWl; ++w) {
                const double m = std::clamp(wlMeans[w], 0.0625, static_cast<double>(capSys));
                ld.v[w] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(m * 16.0)));
                const double qw = modelWlWeights[w] > 0.0 ? modelWlWeights[w] : 1.0;
                meanM += qw * m;
                wSumM += qw;
            }
            const double ov = wSumM > 0.0 ? (meanM / wSumM) : overallMean;
            for (std::size_t w = copyWl; w < activeWl; ++w)
                ld.v[w] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(std::clamp(ov, 0.0625, static_cast<double>(capSys)) * 16.0)));
            ld.v[activeWl] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(std::clamp(ov, 0.0625, static_cast<double>(capSys)) * 16.0)));
        } else if (activeWl >= 2) {
            for (std::size_t w = 0; w < activeWl; ++w) {
                const double m = out.wlWeightSum[w] > 1e-12 ? (wlAccum[w] / out.wlWeightSum[w]) : overallMean;
                ld.v[w] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(std::max(0.125, m) * 16.0)));
            }
            ld.v[activeWl] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(std::max(0.125, overallMean) * 16.0)));
        } else {
            ld.v[0] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(std::max(0.125, overallMean) * 16.0)));
        }
        out.nodeLoad4[u] = ld;
    }
    return out;
}

SpanAuditStage captureSpanAudit(std::string_view name, const Dag& dag,
                                const ScenarioBaseWeights& scen) {
    SpanAuditStage st;
    st.name = std::string(name);
    st.nodes = dag.order.size();
    std::size_t maxLvl = 0;
    for (auto u : dag.order) {
        const auto& nd = dag.nodes[u];
        st.edges += nd.pred.size();
        st.staticWork += nd.cost;
        st.staticSpan = std::max(st.staticSpan, nd.distTop + nd.cost + nd.distTail);
        st.calibratedWork += nd.optCost;
        st.calibratedSpan = std::max(st.calibratedSpan, nd.optDistTop + nd.optCost + nd.optDistTail);
        maxLvl = std::max(maxLvl, nd.level);
    }
    st.depth = dag.order.empty() ? 0 : (maxLvl + 1);

    if (scen.K >= 2 && !dag.order.empty()) {
        const std::size_t K = scen.K;
        const std::size_t n = dag.nodes.size();
        std::vector<uint32_t> dp(n * K, 0);
        std::vector<uint32_t> sp(K, 0);
        std::vector<uint32_t> wCluster(K, 0);
        for (auto u : dag.order) {
            const auto& nd = dag.nodes[u];
            std::ranges::fill(wCluster, 0);
            for (auto m : nd.members) {
                if (m >= scen.numOrig) continue;
                const uint32_t* src = scen.dur.data() + static_cast<std::size_t>(m) * K;
                for (std::size_t r = 0; r < K; ++r)
                    wCluster[r] += src[r];
            }
            uint32_t* dst = dp.data() + static_cast<std::size_t>(u) * K;
            for (auto p : nd.pred) {
                const uint32_t* pArr = dp.data() + static_cast<std::size_t>(p) * K;
                for (std::size_t r = 0; r < K; ++r)
                    if (pArr[r] > dst[r]) dst[r] = pArr[r];
            }
            const uint32_t minClusterFloor = static_cast<uint32_t>(
                std::max<std::size_t>(1, (nd.members.size() + 7) / 8));
            for (std::size_t r = 0; r < K; ++r) {
                dst[r] += std::max(wCluster[r], minClusterFloor);
                if (dst[r] > sp[r]) sp[r] = dst[r];
            }
        }
        double sumSp = 0.0;
        std::vector<std::pair<uint32_t, double>> weightedSp(K);
        for (std::size_t r = 0; r < K; ++r) {
            const double q = r < scen.weights.size() ? scen.weights[r] : (1.0 / static_cast<double>(K));
            sumSp += q * static_cast<double>(sp[r]);
            weightedSp[r] = {sp[r], q};
        }
        st.scenarioMeanSpan = sumSp;
        std::ranges::sort(weightedSp, [](const auto& a, const auto& b) { return a.first < b.first; });
        double cumW = 0.0;
        st.scenarioP95Span = static_cast<double>(weightedSp.back().first);
        for (const auto& [val, q] : weightedSp) {
            cumW += q;
            if (cumW >= 0.95) {
                st.scenarioP95Span = static_cast<double>(val);
                break;
            }
        }
    }
    return st;
}

// Compute exact deduplicated distinct 64B cache lines transferred across each directed
// DAG edge (u -> v). Pure WAR/WAW/Effect edges have 0 data cache lines (sync-only!).
std::unordered_map<uint64_t, uint32_t> buildEdgeCacheLines(
    const Graph& graph, const Schedule& schedule, const std::vector<uint32_t>& ownerOfNode) {
    std::unordered_map<uint64_t, uint32_t> edgeBytes;
    std::vector<uint32_t> dstList;
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode || row.producer >= ownerOfNode.size()) continue;
        const uint32_t src = ownerOfNode[row.producer];
        if (src == UINT32_MAX) continue;
        uint32_t valBytes = 8;
        if (row.value) {
            const int32_t w = graph.valueWidth(row.value);
            valBytes = w > 0 ? static_cast<uint32_t>((w + 7) / 8) : 1u;
        }
        dstList.clear();
        for (auto v : row.consumers) {
            if (v >= ownerOfNode.size()) continue;
            const uint32_t dst = ownerOfNode[v];
            if (dst == UINT32_MAX || dst == src) continue;
            dstList.push_back(dst);
        }
        if (dstList.empty()) continue;
        if (dstList.size() > 1) {
            std::ranges::sort(dstList);
            dstList.erase(std::unique(dstList.begin(), dstList.end()), dstList.end());
        }
        for (uint32_t dst : dstList) {
            const uint64_t key = (static_cast<uint64_t>(src) << 32) | dst;
            edgeBytes[key] += valBytes;
        }
    }
    for (auto& [k, bytes] : edgeBytes) {
        bytes = std::clamp<uint32_t>((bytes + 63u) / 64u, 1u, 64u);
    }
    return edgeBytes;
}

// Phase-6 P6C.1 + m6b: Post-Coarsen Bandwidth-Aware Exact Transitive-Reduced Cross-CCD Task FM +
// 4D/Static/Task Balance Certifier. Operates on the ~2,100-task coarsened DAG (C >= 4 only; 8T/16T
// untouched) in <15ms before colocateCriticalSpine(): computes exact bitset transitive reduction
// weighted by (10 + min(segEdgeLines, 64)) so heavy grh_storage_ readers (e.g. T699 2,858 reads)
// stay colocated with their producer CCD while minimizing emitted cross-CCD edges.
void refineTaskCcdCut4D(Dag& dag, std::size_t threads, const MTaskPlanOptions& options,
                        bool hasGuide, const std::unordered_map<uint64_t, uint32_t>& segEdgeLines,
                        const ScenarioBaseWeights* scenAudit) {
    const auto B = options.coresPerCcd;
    const auto C = B > 0 ? threads / B : 1;
    const std::size_t M = dag.order.size();
    if (C < 4 || C * B != threads || M < C * 4 || !hasGuide)
        return;
    if (const auto* v = std::getenv("GRHSIM_TASK_CCD_FM"); v && v[0] == '0')
        return;

    auto& nodes = dag.nodes;
    const auto n = nodes.size();
    std::vector<uint32_t> nodeToIdx(n, UINT32_MAX);
    std::vector<NodeId> idxToNode(M);
    std::vector<uint8_t> isFast(M, 0), isLocked(M, 0);
    std::vector<uint32_t> ccd(M, 0), part(M, 0);
    std::vector<uint64_t> taskStat(M, 1);
    const bool use4D = options.multiWlBalance && scenAudit && !scenAudit->nodeLoad4.empty();
    const std::size_t numDims = use4D ? scenAudit->numDims : 1;
    std::vector<Load4> taskLoad4(M);

    for (uint32_t i = 0; i < M; ++i) {
        const NodeId u = dag.order[i];
        nodeToIdx[u] = i;
        idxToNode[i] = u;
        isFast[i] = (nodes[u].eventClass == EventClass::FastClock) ? 1u : 0u;
        isLocked[i] = nodes[u].ccdLocked ? 1u : 0u;
        ccd[i] = static_cast<uint32_t>(std::min<std::size_t>(C - 1, nodes[u].ccd));
        part[i] = static_cast<uint32_t>(std::min<std::size_t>(threads - 1, nodes[u].part));
        taskStat[i] = std::max<uint64_t>(1, nodes[u].cost);
        if (use4D) {
            Load4 ld{};
            for (auto m : nodes[u].members)
                if (m < scenAudit->nodeLoad4.size())
                    ld.add(scenAudit->nodeLoad4[m], numDims);
            if (!ld.anyPositive(numDims))
                ld.v[0] = std::max<uint64_t>(1, nodes[u].optCost) * 16;
            taskLoad4[i] = ld;
        } else {
            taskLoad4[i].v[0] = std::max<uint64_t>(1, nodes[u].optCost) * 16;
        }
    }

    // Build exact transitive-reduced undirected adjacency weighted by (10 + min(cacheLines, 64))
    // + full undirected adjacency.
    struct TredNbr {
        uint32_t nb;
        uint32_t w;
    };
    const std::size_t W = (M + 63) / 64;
    std::vector<uint64_t> reach(M * W, 0);
    std::vector<std::vector<TredNbr>> tredAdj(M);
    std::vector<std::vector<uint32_t>> fullAdj(M);
    std::size_t totalTredEdges = 0;
    std::vector<uint32_t> sortedSucc;
    auto edgeCacheLines = [&](uint32_t i, uint32_t j) -> uint32_t {
        const NodeId ui = idxToNode[i], uj = idxToNode[j];
        uint32_t lines = 0;
        if (const auto it = segEdgeLines.find((static_cast<uint64_t>(ui) << 32) | uj); it != segEdgeLines.end())
            lines += it->second;
        if (const auto it = segEdgeLines.find((static_cast<uint64_t>(uj) << 32) | ui); it != segEdgeLines.end())
            lines += it->second;
        return std::min<uint32_t>(lines, 48u);
    };
    for (int64_t ii = static_cast<int64_t>(M) - 1; ii >= 0; --ii) {
        const uint32_t i = static_cast<uint32_t>(ii);
        sortedSucc.clear();
        for (auto sv : nodes[idxToNode[i]].succ) {
            const uint32_t si = nodeToIdx[sv];
            if (si != UINT32_MAX && si > i) {
                sortedSucc.push_back(si);
                fullAdj[i].push_back(si);
                fullAdj[si].push_back(i);
            }
        }
        std::ranges::sort(sortedSucc);
        sortedSucc.erase(std::unique(sortedSucc.begin(), sortedSucc.end()), sortedSucc.end());
        uint64_t* ri = reach.data() + static_cast<std::size_t>(i) * W;
        for (uint32_t j : sortedSucc) {
            if ((ri[j >> 6] & (uint64_t{1} << (j & 63))) == 0) {
                const uint32_t ew = 16u + edgeCacheLines(i, j);
                tredAdj[i].push_back({j, ew});
                tredAdj[j].push_back({i, ew});
                ++totalTredEdges;
                ri[j >> 6] |= (uint64_t{1} << (j & 63));
                const uint64_t* rj = reach.data() + static_cast<std::size_t>(j) * W;
                for (std::size_t w = 0; w < W; ++w)
                    ri[w] |= rj[w];
            }
        }
    }
    if (totalTredEdges == 0) return;

    auto countTredXccd = [&]() -> std::size_t {
        std::size_t xc = 0;
        for (uint32_t i = 0; i < M; ++i)
            for (const auto& e : tredAdj[i])
                if (i < e.nb && ccd[i] != ccd[e.nb]) ++xc;
        return xc;
    };

    std::vector<Load4> ccdLoad4(C);
    std::vector<uint64_t> ccdStat(C, 0), ccdCnt(C, 0), coreLoad(threads, 0);
    for (uint32_t i = 0; i < M; ++i) {
        if (!isFast[i]) continue;
        ccdLoad4[ccd[i]].add(taskLoad4[i], numDims);
        ccdStat[ccd[i]] += taskStat[i];
        ++ccdCnt[ccd[i]];
        coreLoad[part[i]] += taskLoad4[i].v[numDims - 1];
    }

    auto ratioOf = [](std::span<const uint64_t> arr) -> double {
        uint64_t lo = UINT64_MAX, hi = 0;
        for (auto v : arr) { lo = std::min(lo, v); hi = std::max(hi, v); }
        return lo > 0 ? static_cast<double>(hi) / static_cast<double>(lo) : (hi > 0 ? 1e6 : 1.0);
    };
    auto dimRatio = [&](std::size_t d) -> double {
        uint64_t lo = UINT64_MAX, hi = 0;
        for (std::size_t c = 0; c < C; ++c) {
            lo = std::min(lo, ccdLoad4[c].v[d]);
            hi = std::max(hi, ccdLoad4[c].v[d]);
        }
        return lo > 0 ? static_cast<double>(hi) / static_cast<double>(lo) : (hi > 0 ? 1e6 : 1.0);
    };

    constexpr double kTarget4D = 1.13;
    constexpr double kTargetStat = 1.92;
    constexpr double kTargetTasks = 1.65;

    auto checkDelta = [&](uint32_t src, uint32_t dst,
                          const Load4& sOut, uint64_t statOut, uint64_t cntOut,
                          const Load4& dOut, uint64_t statIn, uint64_t cntIn) -> bool {
        // 1. Check all 4D live dims
        for (std::size_t d = 0; d < numDims; ++d) {
            uint64_t oldLo = UINT64_MAX, oldHi = 0, newLo = UINT64_MAX, newHi = 0;
            for (std::size_t c = 0; c < C; ++c) {
                const uint64_t ov = ccdLoad4[c].v[d];
                oldLo = std::min(oldLo, ov);
                oldHi = std::max(oldHi, ov);
                uint64_t nv = ov;
                if (c == src) nv = (nv + dOut.v[d] >= sOut.v[d]) ? (nv + dOut.v[d] - sOut.v[d]) : 0;
                else if (c == dst) nv = (nv + sOut.v[d] >= dOut.v[d]) ? (nv + sOut.v[d] - dOut.v[d]) : 0;
                newLo = std::min(newLo, nv);
                newHi = std::max(newHi, nv);
            }
            const double oldR = oldLo > 0 ? static_cast<double>(oldHi) / static_cast<double>(oldLo) : 1e6;
            const double newR = newLo > 0 ? static_cast<double>(newHi) / static_cast<double>(newLo) : 1e6;
            if (newR > kTarget4D && newR > oldR + 1e-6) return false;
        }
        // 2. Check static balance
        {
            uint64_t oldLo = UINT64_MAX, oldHi = 0, newLo = UINT64_MAX, newHi = 0;
            for (std::size_t c = 0; c < C; ++c) {
                const uint64_t ov = ccdStat[c];
                oldLo = std::min(oldLo, ov);
                oldHi = std::max(oldHi, ov);
                uint64_t nv = ov;
                if (c == src) nv = (nv + statIn >= statOut) ? (nv + statIn - statOut) : 0;
                else if (c == dst) nv = (nv + statOut >= statIn) ? (nv + statOut - statIn) : 0;
                newLo = std::min(newLo, nv);
                newHi = std::max(newHi, nv);
            }
            const double oldR = oldLo > 0 ? static_cast<double>(oldHi) / static_cast<double>(oldLo) : 1e6;
            const double newR = newLo > 0 ? static_cast<double>(newHi) / static_cast<double>(newLo) : 1e6;
            if (newR > kTargetStat && newR > oldR + 1e-6) return false;
        }
        // 3. Check task count balance
        {
            uint64_t oldLo = UINT64_MAX, oldHi = 0, newLo = UINT64_MAX, newHi = 0;
            for (std::size_t c = 0; c < C; ++c) {
                const uint64_t ov = ccdCnt[c];
                oldLo = std::min(oldLo, ov);
                oldHi = std::max(oldHi, ov);
                uint64_t nv = ov;
                if (c == src) nv = (nv + cntIn >= cntOut) ? (nv + cntIn - cntOut) : 0;
                else if (c == dst) nv = (nv + cntOut >= cntIn) ? (nv + cntOut - cntIn) : 0;
                newLo = std::min(newLo, nv);
                newHi = std::max(newHi, nv);
            }
            const double oldR = oldLo > 0 ? static_cast<double>(oldHi) / static_cast<double>(oldLo) : 1e6;
            const double newR = newLo > 0 ? static_cast<double>(newHi) / static_cast<double>(newLo) : 1e6;
            if (newR > kTargetTasks && newR > oldR + 1e-6) return false;
        }
        return true;
    };

    auto applySingleMove = [&](uint32_t i, uint32_t dst) {
        const uint32_t src = ccd[i];
        ccdLoad4[src].sub(taskLoad4[i], numDims);
        ccdLoad4[dst].add(taskLoad4[i], numDims);
        ccdStat[src] -= taskStat[i];
        ccdStat[dst] += taskStat[i];
        --ccdCnt[src];
        ++ccdCnt[dst];
        coreLoad[part[i]] = coreLoad[part[i]] >= taskLoad4[i].v[numDims - 1]
            ? (coreLoad[part[i]] - taskLoad4[i].v[numDims - 1]) : 0;
        // Pick core in dst with highest bandwidth-weighted tredAdj affinity (tie-broken by min coreLoad).
        uint32_t bestCore = static_cast<uint32_t>(dst * B);
        int bestAff = -1;
        for (std::size_t b = 0; b < B; ++b) {
            const uint32_t p = static_cast<uint32_t>(dst * B + b);
            int aff = 0;
            for (const auto& e : tredAdj[i])
                if (part[e.nb] == p) aff += static_cast<int>(e.w);
            if (aff > bestAff || (aff == bestAff && coreLoad[p] < coreLoad[bestCore])) {
                bestAff = aff;
                bestCore = p;
            }
        }
        ccd[i] = dst;
        part[i] = bestCore;
        coreLoad[bestCore] += taskLoad4[i].v[numDims - 1];
    };

    const std::size_t initXccd = countTredXccd();
    const double initStatR = ratioOf(ccdStat);
    const double initTaskR = ratioOf(ccdCnt);
    std::size_t fmMoves = 0, fmSwaps = 0, balMoves = 0;
    std::vector<uint32_t> order(M);
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::sort(order, [&](uint32_t a, uint32_t b) {
        if (tredAdj[a].size() != tredAdj[b].size()) return tredAdj[a].size() > tredAdj[b].size();
        return a < b;
    });
    const Load4 zeroLoad{};

    for (int round = 0; round < 16; ++round) {
        bool progress = false;

        // Phase A: Gentle balance repair if any of (4D live, stat, tasks) exceeds target.
        for (int step = 0; step < 64; ++step) {
            double maxViol = 0.0;
            int violKind = -1; // 0..3 = 4D dim, 4 = stat, 5 = tasks
            uint32_t hiC = 0, loC = 0;
            for (std::size_t d = 0; d < numDims; ++d) {
                const double r = dimRatio(d);
                if (r > kTarget4D && (r - kTarget4D) > maxViol) {
                    maxViol = r - kTarget4D;
                    violKind = static_cast<int>(d);
                    uint64_t lo = UINT64_MAX, hi = 0;
                    for (uint32_t c = 0; c < C; ++c) {
                        if (ccdLoad4[c].v[d] < lo) { lo = ccdLoad4[c].v[d]; loC = c; }
                        if (ccdLoad4[c].v[d] > hi) { hi = ccdLoad4[c].v[d]; hiC = c; }
                    }
                }
            }
            if (const double sr = ratioOf(ccdStat); sr > kTargetStat && (sr - kTargetStat) * 0.5 > maxViol) {
                maxViol = (sr - kTargetStat) * 0.5;
                violKind = 4;
                uint64_t lo = UINT64_MAX, hi = 0;
                for (uint32_t c = 0; c < C; ++c) {
                    if (ccdStat[c] < lo) { lo = ccdStat[c]; loC = c; }
                    if (ccdStat[c] > hi) { hi = ccdStat[c]; hiC = c; }
                }
            }
            if (const double tr = ratioOf(ccdCnt); tr > kTargetTasks && (tr - kTargetTasks) * 0.5 > maxViol) {
                maxViol = (tr - kTargetTasks) * 0.5;
                violKind = 5;
                uint64_t lo = UINT64_MAX, hi = 0;
                for (uint32_t c = 0; c < C; ++c) {
                    if (ccdCnt[c] < lo) { lo = ccdCnt[c]; loC = c; }
                    if (ccdCnt[c] > hi) { hi = ccdCnt[c]; hiC = c; }
                }
            }
            if (violKind < 0 || hiC == loC) break;

            uint32_t bestI = UINT32_MAX;
            int bestWGain = -36; // Never rip high-bandwidth (>=20 cache-line) readers away from producer CCD!
            int bestGain = -3;
            double bestDrop = 0.0;
            for (uint32_t i : order) {
                if (!isFast[i] || isLocked[i] || ccd[i] != hiC) continue;
                if (!checkDelta(hiC, loC, taskLoad4[i], taskStat[i], 1, zeroLoad, 0, 0)) continue;
                double drop = 0.0;
                if (violKind < 4) {
                    const double oldV = static_cast<double>(ccdLoad4[hiC].v[violKind]) /
                        std::max(1.0, static_cast<double>(ccdLoad4[loC].v[violKind]));
                    const double newV = static_cast<double>(ccdLoad4[hiC].v[violKind] - taskLoad4[i].v[violKind]) /
                        std::max(1.0, static_cast<double>(ccdLoad4[loC].v[violKind] + taskLoad4[i].v[violKind]));
                    drop = oldV - newV;
                } else if (violKind == 4) {
                    const double oldV = static_cast<double>(ccdStat[hiC]) / std::max(1.0, static_cast<double>(ccdStat[loC]));
                    const double newV = static_cast<double>(ccdStat[hiC] - taskStat[i]) /
                        std::max(1.0, static_cast<double>(ccdStat[loC] + taskStat[i]));
                    drop = oldV - newV;
                } else {
                    drop = 0.01;
                }
                if (drop <= 1e-5) continue;
                int srcDeg = 0, dstDeg = 0, srcW = 0, dstW = 0;
                for (const auto& e : tredAdj[i]) {
                    if (ccd[e.nb] == hiC) { ++srcDeg; srcW += static_cast<int>(e.w); }
                    else if (ccd[e.nb] == loC) { ++dstDeg; dstW += static_cast<int>(e.w); }
                }
                const int gain = dstDeg - srcDeg;
                const int wGain = dstW - srcW;
                if (gain < -2 || wGain < -35) continue;
                if (wGain > bestWGain || (wGain == bestWGain && (gain > bestGain || (gain == bestGain && drop > bestDrop)))) {
                    bestWGain = wGain;
                    bestGain = gain;
                    bestDrop = drop;
                    bestI = i;
                }
            }
            if (bestI == UINT32_MAX) break;
            applySingleMove(bestI, loC);
            ++balMoves;
            progress = true;
        }

        // Phase B1: Bandwidth-aware strict transitive-reduced cross-CCD cut-reducing single moves.
        std::vector<std::tuple<uint32_t, uint32_t, int>> blocked;
        std::array<int, 64> degTred{}, degW{}, degFull{};
        for (uint32_t i : order) {
            if (!isFast[i] || isLocked[i]) continue;
            const uint32_t src = ccd[i];
            for (std::size_t c = 0; c < C; ++c) { degTred[c] = 0; degW[c] = 0; degFull[c] = 0; }
            for (const auto& e : tredAdj[i]) {
                ++degTred[ccd[e.nb]];
                degW[ccd[e.nb]] += static_cast<int>(e.w);
            }
            for (uint32_t nb : fullAdj[i]) ++degFull[ccd[nb]];

            uint32_t bestDst = src;
            int bestWGain = 0;
            int bestGain = 0;
            int bestFullGain = 0;
            uint32_t bestBlockedDst = src;
            int bestBlockedWGain = 0;
            for (uint32_t dst = 0; dst < C; ++dst) {
                if (dst == src) continue;
                const int gT = degTred[dst] - degTred[src];
                const int gW = degW[dst] - degW[src];
                const int gF = degFull[dst] - degFull[src];
                // Never increase emitted xCCD edge count; accept if either xCCD drops with non-neg
                // bandwidth OR xCCD is flat while saving >= 16 cache lines of remote L3 misses!
                if (!((gT > 0 && gW >= 0) || (gT >= 0 && gW >= 16))) continue;
                if (checkDelta(src, dst, taskLoad4[i], taskStat[i], 1, zeroLoad, 0, 0)) {
                    if (gW > bestWGain || (gW == bestWGain && (gT > bestGain || (gT == bestGain && gF > bestFullGain)))) {
                        bestWGain = gW;
                        bestGain = gT;
                        bestFullGain = gF;
                        bestDst = dst;
                    }
                } else if (gW > bestBlockedWGain) {
                    bestBlockedWGain = gW;
                    bestBlockedDst = dst;
                }
            }
            if (bestDst != src) {
                applySingleMove(i, bestDst);
                ++fmMoves;
                progress = true;
            } else if (bestBlockedDst != src) {
                blocked.emplace_back(i, bestBlockedDst, bestBlockedWGain);
            }
        }

        // Phase B2: Balance-neutral 2-way CCD swaps among blocked cut-improving tasks.
        if (blocked.size() >= 2) {
            std::vector<uint8_t> swapped(M, 0);
            for (std::size_t a = 0; a < blocked.size(); ++a) {
                const auto [ia, dstA, _ga] = blocked[a];
                if (swapped[ia]) continue;
                const uint32_t srcA = ccd[ia];
                if (srcA == dstA) continue;
                std::size_t bestB = SIZE_MAX;
                int bestNetW = 0;
                for (std::size_t b = a + 1; b < blocked.size(); ++b) {
                    const auto [ib, dstB, _gb] = blocked[b];
                    if (swapped[ib] || ccd[ib] != dstA || dstB != srcA) continue;
                    int ga = 0, gb = 0, wa = 0, wb = 0;
                    int adjW = 0;
                    bool adj = false;
                    for (const auto& e : tredAdj[ia]) {
                        if (e.nb == ib) { adj = true; adjW = static_cast<int>(e.w); }
                        if (ccd[e.nb] == dstA) { ++ga; wa += static_cast<int>(e.w); }
                        else if (ccd[e.nb] == srcA) { --ga; wa -= static_cast<int>(e.w); }
                    }
                    for (const auto& e : tredAdj[ib]) {
                        if (ccd[e.nb] == srcA) { ++gb; wb += static_cast<int>(e.w); }
                        else if (ccd[e.nb] == dstA) { --gb; wb -= static_cast<int>(e.w); }
                    }
                    const int netT = ga + gb - (adj ? 2 : 0);
                    const int netW = wa + wb - (adj ? 2 * adjW : 0);
                    if (netT < 0 || netW <= bestNetW) continue;
                    if (!checkDelta(srcA, dstA, taskLoad4[ia], taskStat[ia], 1,
                                    taskLoad4[ib], taskStat[ib], 1))
                        continue;
                    bestNetW = netW;
                    bestB = b;
                }
                if (bestB != SIZE_MAX) {
                    const auto [ib, dstB, _gb] = blocked[bestB];
                    applySingleMove(ia, dstA);
                    applySingleMove(ib, dstB);
                    swapped[ia] = 1;
                    swapped[ib] = 1;
                    ++fmSwaps;
                    progress = true;
                }
            }
        }

        if (!progress) break;
    }

    // Write back refined CCD & core assignments to Dag.
    for (uint32_t i = 0; i < M; ++i) {
        if (!isFast[i]) continue;
        nodes[idxToNode[i]].ccd = ccd[i];
        nodes[idxToNode[i]].part = part[i];
    }

    if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
        const std::size_t finalXccd = countTredXccd();
        const double pctA = 100.0 * static_cast<double>(initXccd) / static_cast<double>(totalTredEdges);
        const double pctB = 100.0 * static_cast<double>(finalXccd) / static_cast<double>(totalTredEdges);
        std::fprintf(stderr,
                     "[mtask-dbg-task-ccd-fm] tredXccd=%zu->%zu (%.2f%%->%.2f%% of %zu) moves=%zu swaps=%zu balMoves=%zu stat=%.3f->%.3f tasks=%.3f->%.3f live4D=[",
                     initXccd, finalXccd, pctA, pctB, totalTredEdges,
                     fmMoves, fmSwaps, balMoves, initStatR, ratioOf(ccdStat), initTaskR, ratioOf(ccdCnt));
        for (std::size_t d = 0; d < numDims; ++d)
            std::fprintf(stderr, "%s%.3f", d ? "," : "", dimRatio(d));
        std::fprintf(stderr, "]\n");
    }
}

// P3B + P4.1: Exact Top-K Soft-Max Segment-Level (len=1..4) Critical-Path Spine De-Ping-Pong
// with 4D Multi-Workload Balance Guard, Feasible Cold Counter-Swap, and Raw-xCCD Cut Guard.
void colocateCriticalSpine(Dag& dag, std::size_t threads, const MTaskPlanOptions& options,
                           bool hasGuide, const cost::HwCostPriors& priors,
                           const std::unordered_map<uint64_t, uint32_t>& segEdgeLines,
                           const ScenarioBaseWeights* scenAudit = nullptr) {
    const auto B = options.coresPerCcd;
    const auto C = threads / B;
    const std::size_t M = dag.order.size();
    if (C < 2 || C * B != threads || M < 4)
        return;

    auto& nodes = dag.nodes;
    const auto n = nodes.size();
    const auto wOf = [&](NodeId u) -> uint64_t {
        if (hasGuide)
            return std::max<uint64_t>(1, nodes[u].scenCost > 0 ? nodes[u].scenCost : nodes[u].optCost);
        return std::max<uint64_t>(1, nodes[u].cost);
    };

    // Compact CSR SpineGraph indexed 0..M-1 in topological order (zero hash lookups in inner loops).
    std::vector<uint32_t> nodeToIdx(n, UINT32_MAX);
    std::vector<NodeId> idxToNode(M);
    std::vector<uint64_t> w(M, 1);
    std::vector<uint8_t> isFast(M, 0);
    std::vector<uint8_t> isLocked(M, 0);
    std::vector<uint32_t> ccd(M, 0);
    std::vector<uint32_t> part(M, 0);
    const bool use4D = options.multiWlBalance && scenAudit && !scenAudit->nodeLoad4.empty();
    const std::size_t numDims4D = use4D ? scenAudit->numDims : 1;
    std::vector<Load4> taskLoad4(M);
    for (uint32_t i = 0; i < M; ++i) {
        const NodeId u = dag.order[i];
        nodeToIdx[u] = i;
        idxToNode[i] = u;
        w[i] = wOf(u);
        isFast[i] = (nodes[u].eventClass == EventClass::FastClock) ? 1u : 0u;
        isLocked[i] = nodes[u].ccdLocked ? 1u : 0u;
        ccd[i] = static_cast<uint32_t>(std::min<std::size_t>(C - 1, nodes[u].ccd));
        part[i] = static_cast<uint32_t>(std::min<std::size_t>(threads - 1, nodes[u].part));
        if (use4D) {
            Load4 ld{};
            for (auto m : nodes[u].members)
                if (m < scenAudit->nodeLoad4.size())
                    ld.add(scenAudit->nodeLoad4[m], numDims4D);
            if (!ld.anyPositive(numDims4D))
                ld.v[0] = w[i] * 16;
            taskLoad4[i] = ld;
        } else {
            taskLoad4[i].v[0] = w[i] * 16;
        }
    }

    struct CsrEdge {
        uint32_t other;
        uint32_t crossTicks;
    };
    std::vector<uint32_t> predOff(M + 1, 0), succOff(M + 1, 0);
    std::vector<CsrEdge> predEdges, succEdges;
    for (uint32_t i = 0; i < M; ++i) {
        predOff[i] = static_cast<uint32_t>(predEdges.size());
        const NodeId v = idxToNode[i];
        for (auto pu : nodes[v].pred) {
            const uint32_t pi = nodeToIdx[pu];
            if (pi == UINT32_MAX) continue;
            uint32_t lat = 0;
            if (!hasGuide) {
                lat = static_cast<uint32_t>(std::min<uint64_t>(
                    UINT32_MAX / 4, std::max<uint64_t>(32, 4 * std::min<uint64_t>(w[pi], w[i]))));
            } else {
                uint32_t lines = 0;
                if (const auto it = segEdgeLines.find((uint64_t(pu) << 32) | uint64_t(v));
                    it != segEdgeLines.end())
                    lines = it->second;
                lat = static_cast<uint32_t>(std::max<int64_t>(
                    1, std::llround(priors.edgeLatencyTicks(cost::DistanceClass::CrossCcd, lines, true))));
            }
            predEdges.push_back({pi, lat});
        }
    }
    predOff[M] = static_cast<uint32_t>(predEdges.size());
    for (uint32_t i = 0; i < M; ++i) {
        succOff[i] = static_cast<uint32_t>(succEdges.size());
        const NodeId u = idxToNode[i];
        for (auto sv : nodes[u].succ) {
            const uint32_t si = nodeToIdx[sv];
            if (si == UINT32_MAX) continue;
            uint32_t lat = 0;
            if (!hasGuide) {
                lat = static_cast<uint32_t>(std::min<uint64_t>(
                    UINT32_MAX / 4, std::max<uint64_t>(32, 4 * std::min<uint64_t>(w[i], w[si]))));
            } else {
                uint32_t lines = 0;
                if (const auto it = segEdgeLines.find((uint64_t(u) << 32) | uint64_t(sv));
                    it != segEdgeLines.end())
                    lines = it->second;
                lat = static_cast<uint32_t>(std::max<int64_t>(
                    1, std::llround(priors.edgeLatencyTicks(cost::DistanceClass::CrossCcd, lines, true))));
            }
            succEdges.push_back({si, lat});
        }
    }
    succOff[M] = static_cast<uint32_t>(succEdges.size());

    std::vector<uint64_t> ccdLoad(C, 0);
    std::vector<uint64_t> partLoad(threads, 0);
    std::vector<Load4> ccdLoad4(C);
    uint64_t totalW = 0;
    for (uint32_t i = 0; i < M; ++i) {
        if (!isFast[i]) continue;
        ccdLoad[ccd[i]] += w[i];
        ccdLoad4[ccd[i]].add(taskLoad4[i], numDims4D);
        partLoad[part[i]] += w[i];
        totalW += w[i];
    }
    const uint64_t meanLoad = std::max<uint64_t>(1, totalW / C);
    const uint64_t maxAllowed = meanLoad + std::max<uint64_t>(1, meanLoad * 8 / 100);
    const auto [spineRatioNum, spineRatioDen] = quantizeRatio(options.ccdRatioMax);
    // Verify a proposed transfer of (wS4: src -> dst) and (wQ4: dst -> src) preserves 4D balance.
    auto check4DMoveOk = [&](uint32_t src, uint32_t dst, const Load4& wS4, const Load4& wQ4) -> bool {
        if (!options.multiWlBalance) return true;
        for (std::size_t d = 0; d < numDims4D; ++d) {
            uint64_t oldLo = UINT64_MAX, oldHi = 0;
            uint64_t newLo = UINT64_MAX, newHi = 0;
            for (std::size_t c = 0; c < C; ++c) {
                const uint64_t curV = ccdLoad4[c].v[d];
                oldLo = std::min(oldLo, curV);
                oldHi = std::max(oldHi, curV);
                uint64_t nxtV = curV;
                if (c == src) {
                    nxtV = (nxtV + wQ4.v[d] >= wS4.v[d]) ? (nxtV + wQ4.v[d] - wS4.v[d]) : 0;
                } else if (c == dst) {
                    nxtV = (nxtV + wS4.v[d] >= wQ4.v[d]) ? (nxtV + wS4.v[d] - wQ4.v[d]) : 0;
                }
                newLo = std::min(newLo, nxtV);
                newHi = std::max(newHi, nxtV);
            }
            if (exactRatioLe(newHi, newLo, spineRatioNum, spineRatioDen))
                continue;
            // If already above target on dim d, forbid making the ratio worse.
            if (exactRatioLe(oldHi, oldLo, spineRatioNum, spineRatioDen))
                return false;
            if (newLo == 0) return false;
            if (static_cast<__int128>(newHi) * static_cast<__int128>(oldLo) >
                static_cast<__int128>(oldHi) * static_cast<__int128>(newLo))
                return false;
        }
        return true;
    };

    std::size_t curRawXccd = 0;
    for (uint32_t i = 0; i < M; ++i) {
        const uint32_t cu = ccd[i];
        for (uint32_t e = succOff[i]; e < succOff[i + 1]; ++e)
            if (ccd[succEdges[e].other] != cu) ++curRawXccd;
    }
    const std::size_t initRawXccd = curRawXccd;
    const std::size_t maxRawXccd = initRawXccd + std::max<std::size_t>(8, initRawXccd / 100);

    const std::size_t K = options.spineSegments ? std::clamp<std::size_t>(options.spineTopK, 1, 16) : 1;
    const std::size_t maxSeg = options.spineSegments ? std::clamp<std::size_t>(options.spineMaxSegment, 1, 8) : 1;
    const bool allowSwap = options.spineSegments && options.spineCounterSwap;
    const double tau = hasGuide ? 370.0 : std::max(32.0, static_cast<double>(meanLoad) / 16.0);

    struct PathEntry {
        uint64_t ticks = 0;
        uint32_t pred = UINT32_MAX;
        uint8_t predRank = 0;
        uint16_t crossHops = 0;
    };
    struct TopKResult {
        uint64_t p1 = 0;
        double fTau = 0.0;
        double hTau = 0.0;
        std::size_t p1Hops = 0;
        std::vector<std::vector<uint32_t>> paths;
    };

    std::vector<PathEntry> dp(M * K);
    std::vector<uint8_t> dpCount(M, 0);
    std::vector<PathEntry> candBuf;
    candBuf.reserve(256);

    auto evalTopK = [&](bool extractPaths) -> TopKResult {
        std::ranges::fill(dpCount, 0);
        for (uint32_t v = 0; v < M; ++v) {
            const uint32_t cv = ccd[v];
            const uint64_t wv = w[v];
            const uint32_t eb = predOff[v], ee = predOff[v + 1];
            if (eb == ee) {
                dp[v * K] = {wv, UINT32_MAX, 0, 0};
                dpCount[v] = 1;
                continue;
            }
            candBuf.clear();
            for (uint32_t e = eb; e < ee; ++e) {
                const uint32_t u = predEdges[e].other;
                const bool cross = (ccd[u] != cv);
                const uint64_t addLat = cross ? predEdges[e].crossTicks : 0;
                const uint16_t addHop = cross ? 1u : 0u;
                const uint8_t uc = dpCount[u];
                for (uint8_t r = 0; r < uc; ++r) {
                    const auto& pe = dp[u * K + r];
                    candBuf.push_back({pe.ticks + addLat + wv, u, r,
                                       static_cast<uint16_t>(pe.crossHops + addHop)});
                }
            }
            const auto keep = std::min<std::size_t>(K, candBuf.size());
            std::ranges::partial_sort(candBuf, candBuf.begin() + static_cast<std::ptrdiff_t>(keep),
                                      [](const PathEntry& a, const PathEntry& b) {
                                          if (a.ticks != b.ticks) return a.ticks > b.ticks;
                                          if (a.crossHops != b.crossHops) return a.crossHops > b.crossHops;
                                          return std::pair{a.pred, a.predRank} < std::pair{b.pred, b.predRank};
                                      });
            for (std::size_t r = 0; r < keep; ++r)
                dp[v * K + r] = candBuf[r];
            dpCount[v] = static_cast<uint8_t>(keep);
        }

        // Collect global top-K sinks (only genuine sinks or nodes whose finish exceeds others).
        struct SinkRef {
            uint64_t ticks;
            uint16_t hops;
            uint32_t v;
            uint8_t r;
        };
        std::vector<SinkRef> sinks;
        sinks.reserve(M);
        for (uint32_t v = 0; v < M; ++v) {
            if (succOff[v] != succOff[v + 1]) continue;
            for (uint8_t r = 0; r < dpCount[v]; ++r) {
                const auto& pe = dp[v * K + r];
                sinks.push_back({pe.ticks, pe.crossHops, v, r});
            }
        }
        if (sinks.empty()) {
            for (uint32_t v = 0; v < M; ++v)
                if (dpCount[v] > 0)
                    sinks.push_back({dp[v * K].ticks, dp[v * K].crossHops, v, 0});
        }
        const auto keepK = std::min<std::size_t>(K, sinks.size());
        std::ranges::partial_sort(sinks, sinks.begin() + static_cast<std::ptrdiff_t>(keepK),
                                  [](const SinkRef& a, const SinkRef& b) {
                                      if (a.ticks != b.ticks) return a.ticks > b.ticks;
                                      if (a.hops != b.hops) return a.hops > b.hops;
                                      return std::pair{a.v, a.r} < std::pair{b.v, b.r};
                                  });

        TopKResult res;
        if (keepK == 0) return res;
        res.p1 = sinks[0].ticks;
        res.p1Hops = sinks[0].hops;
        double sumExp = 0.0, sumH = 0.0;
        for (std::size_t i = 0; i < keepK; ++i) {
            const double diff = static_cast<double>(res.p1 - sinks[i].ticks);
            const double ew = diff > 30.0 * tau ? 0.0 : std::exp(-diff / tau);
            sumExp += ew;
            sumH += ew * static_cast<double>(sinks[i].hops);
        }
        res.fTau = static_cast<double>(res.p1) + tau * std::log(std::max(1e-12, sumExp / static_cast<double>(keepK)));
        res.hTau = sumExp > 0.0 ? (sumH / sumExp) : static_cast<double>(res.p1Hops);

        if (extractPaths) {
            res.paths.reserve(keepK);
            for (std::size_t i = 0; i < keepK; ++i) {
                std::vector<uint32_t> p;
                uint32_t cur = sinks[i].v;
                uint8_t r = sinks[i].r;
                while (cur != UINT32_MAX) {
                    p.push_back(cur);
                    const auto& pe = dp[cur * K + r];
                    cur = pe.pred;
                    r = pe.predRank;
                }
                std::ranges::reverse(p);
                res.paths.push_back(std::move(p));
            }
        }
        return res;
    };

    // Fast O(V+E) scalar longest-path & slack evaluator (Level 2 screen + cold counter-swap slack).
    std::vector<uint64_t> scTop(M, 0), scBot(M, 0);
    auto evalScalarSpan = [&](bool withBot) -> uint64_t {
        uint64_t best = 0;
        for (uint32_t v = 0; v < M; ++v) {
            const uint32_t cv = ccd[v];
            uint64_t arr = 0;
            for (uint32_t e = predOff[v]; e < predOff[v + 1]; ++e) {
                const uint32_t u = predEdges[e].other;
                const uint64_t cand = scTop[u] + (ccd[u] != cv ? predEdges[e].crossTicks : 0);
                if (cand > arr) arr = cand;
            }
            scTop[v] = arr + w[v];
            if (scTop[v] > best) best = scTop[v];
        }
        if (withBot) {
            for (uint32_t ri = M; ri-- > 0;) {
                const uint32_t u = ri;
                const uint32_t cu = ccd[u];
                uint64_t bestS = 0;
                for (uint32_t e = succOff[u]; e < succOff[u + 1]; ++e) {
                    const uint32_t v = succEdges[e].other;
                    const uint64_t cand = scBot[v] + (cu != ccd[v] ? succEdges[e].crossTicks : 0);
                    if (cand > bestS) bestS = cand;
                }
                scBot[u] = w[u] + bestS;
            }
        }
        return best;
    };

    // Exact deduplicated incident-edge raw-xCCD cut delta for moving S -> dst and Q -> src.
    std::vector<uint32_t> moveTag(M, 0);
    std::vector<uint32_t> moveCcd(M, 0);
    uint32_t curTag = 0;
    auto deltaRawXccd = [&](std::span<const uint32_t> S, uint32_t dst,
                            std::span<const uint32_t> Q, uint32_t src) -> int64_t {
        ++curTag;
        for (auto u : S) { moveTag[u] = curTag; moveCcd[u] = dst; }
        for (auto q : Q) { moveTag[q] = curTag; moveCcd[q] = src; }
        auto newC = [&](uint32_t x) -> uint32_t { return moveTag[x] == curTag ? moveCcd[x] : ccd[x]; };
        int64_t delta = 0;
        auto scanNode = [&](uint32_t u) {
            const uint32_t oldU = ccd[u], newU = moveCcd[u];
            for (uint32_t e = predOff[u]; e < predOff[u + 1]; ++e) {
                const uint32_t p = predEdges[e].other;
                if (moveTag[p] == curTag) continue; // Counted once on succ side of p!
                delta += (ccd[p] != newU ? 1 : 0) - (ccd[p] != oldU ? 1 : 0);
            }
            for (uint32_t e = succOff[u]; e < succOff[u + 1]; ++e) {
                const uint32_t v = succEdges[e].other;
                const uint32_t oldV = ccd[v], newV = newC(v);
                delta += (newU != newV ? 1 : 0) - (oldU != oldV ? 1 : 0);
            }
        };
        for (auto u : S) scanNode(u);
        for (auto q : Q) scanNode(q);
        return delta;
    };

    // Build edge-latency lookup between consecutive witness-path vertices.
    auto edgeCrossLat = [&](uint32_t u, uint32_t v) -> uint32_t {
        for (uint32_t e = succOff[u]; e < succOff[u + 1]; ++e)
            if (succEdges[e].other == v) return succEdges[e].crossTicks;
        return 0;
    };

    auto curTop = evalTopK(/*extractPaths=*/true);
    const uint64_t initSpan = curTop.p1;
    const std::size_t initHops = curTop.p1Hops;
    std::size_t moves = 0, swapMoves = 0;
    const int maxRounds = 24;

    auto isBetterTopK = [&](const TopKResult& cand, int64_t dCut, const TopKResult& cur) -> bool {
        if (cand.p1 + 1 < cur.p1) return true;
        if (cand.p1 > cur.p1) return false;
        if (cand.fTau + 1.0 < cur.fTau) return true;
        if (cand.fTau > cur.fTau + 1.0) return false;
        if (cand.hTau + 0.05 < cur.hTau) return true;
        if (cand.hTau > cur.hTau + 0.05) return false;
        return dCut < 0;
    };

    std::vector<uint8_t> onTopK(M, 0);
    for (int round = 0; round < maxRounds && !curTop.paths.empty(); ++round) {
        std::ranges::fill(onTopK, 0);
        for (const auto& p : curTop.paths)
            for (auto u : p) onTopK[u] = 1;
        evalScalarSpan(/*withBot=*/true);

        // Precompute cold return pools per CCD (sorted by weight ascending) when counter-swap is enabled.
        std::vector<std::vector<uint32_t>> coldByCcd(C);
        if (allowSwap) {
            const uint64_t minSlack = curTop.p1 / 10;
            for (uint32_t i = 0; i < M; ++i) {
                if (!isFast[i] || onTopK[i] || isLocked[i]) continue;
                const uint64_t thru = scTop[i] + scBot[i] - w[i];
                if (thru + minSlack > curTop.p1) continue;
                coldByCcd[ccd[i]].push_back(i);
            }
            for (std::size_t c = 0; c < C; ++c) {
                std::ranges::sort(coldByCcd[c], [&](uint32_t a, uint32_t b) {
                    return std::pair{w[a], a} < std::pair{w[b], b};
                });
            }
        }

        // Precompute witness path edge latencies for fast Level-1 witness screening.
        std::vector<std::vector<uint32_t>> pathLats(curTop.paths.size());
        for (std::size_t pi = 0; pi < curTop.paths.size(); ++pi) {
            const auto& p = curTop.paths[pi];
            pathLats[pi].resize(p.size() > 1 ? p.size() - 1 : 0);
            for (std::size_t k = 0; k + 1 < p.size(); ++k)
                pathLats[pi][k] = edgeCrossLat(p[k], p[k + 1]);
        }

        struct CandMove {
            std::vector<uint32_t> S;
            std::vector<uint32_t> Q;
            uint32_t src = 0;
            uint32_t dst = 0;
            int64_t dCut = 0;
            uint64_t witP1 = 0;
            double witFtau = 0.0;
            double witHtau = 0.0;
            uint64_t scP1 = 0;
        };
        std::vector<CandMove> cands;
        std::set<std::pair<uint32_t, std::vector<uint32_t>>> seenCand;

        for (const auto& path : curTop.paths) {
            // Partition path into maximal contiguous equal-CCD unlocked FastClock runs, then enumerate subruns len=1..maxSeg.
            for (std::size_t i = 0; i < path.size();) {
                if (!isFast[path[i]] || isLocked[path[i]]) { ++i; continue; }
                const uint32_t runCcd = ccd[path[i]];
                std::size_t j = i + 1;
                while (j < path.size() && isFast[path[j]] && !isLocked[path[j]] && ccd[path[j]] == runCcd) ++j;
                const uint32_t prevCcd = (i > 0) ? ccd[path[i - 1]] : static_cast<uint32_t>(C);
                const uint32_t nextCcd = (j < path.size()) ? ccd[path[j]] : static_cast<uint32_t>(C);
                uint32_t dsts[2] = {static_cast<uint32_t>(C), static_cast<uint32_t>(C)};
                std::size_t nDst = 0;
                if (prevCcd < C && prevCcd != runCcd) dsts[nDst++] = prevCcd;
                if (nextCcd < C && nextCcd != runCcd && nextCcd != prevCcd) dsts[nDst++] = nextCcd;

                for (std::size_t a = i; a < j && nDst > 0; ++a) {
                    const std::size_t maxB = std::min(j, a + maxSeg);
                    for (std::size_t b = a + 1; b <= maxB; ++b) {
                        std::vector<uint32_t> S(path.begin() + static_cast<std::ptrdiff_t>(a),
                                                path.begin() + static_cast<std::ptrdiff_t>(b));
                        std::ranges::sort(S);
                        S.erase(std::unique(S.begin(), S.end()), S.end());
                        uint64_t wS = 0;
                        Load4 wS4{};
                        for (auto u : S) {
                            wS += w[u];
                            wS4.add(taskLoad4[u], numDims4D);
                        }

                        for (std::size_t di = 0; di < nDst; ++di) {
                            const uint32_t dst = dsts[di];
                            if (!seenCand.emplace(dst, S).second) continue;

                            // Check scalar + 4D multi-workload balance or find feasible 1-task / 2-task cold counter-swap Q on dst.
                            std::vector<uint32_t> Q;
                            const Load4 zeroLoad{};
                            const bool directOk = ((ccdLoad[dst] + wS <= maxAllowed) ||
                                                   (ccdLoad[dst] + wS <= ccdLoad[runCcd] && ccdLoad[runCcd] > maxAllowed)) &&
                                                  check4DMoveOk(runCcd, dst, wS4, zeroLoad);
                            if (!directOk) {
                                if (!allowSwap || coldByCcd[dst].empty()) continue;
                                const uint64_t dstCap = std::max(maxAllowed, ccdLoad[dst]);
                                const uint64_t srcCap = std::max(maxAllowed, ccdLoad[runCcd]);
                                const uint64_t lo = (ccdLoad[dst] + wS > dstCap) ? (ccdLoad[dst] + wS - dstCap) : 0;
                                const uint64_t hi = (srcCap + wS >= ccdLoad[runCcd]) ? (srcCap + wS - ccdLoad[runCcd]) : 0;
                                if (lo > hi) continue;
                                const auto& pool = coldByCcd[dst];
                                auto it = std::ranges::lower_bound(pool, lo, {}, [&](uint32_t x) { return w[x]; });
                                // Pick best 1-task swap inside [lo, hi] satisfying 4D balance & minimizing raw xCCD cut delta.
                                int64_t bestQCut = INT64_MAX;
                                uint32_t bestQ1 = UINT32_MAX;
                                std::size_t scanned = 0;
                                for (; it != pool.end() && w[(*it)] <= hi && scanned < 32; ++it, ++scanned) {
                                    const uint32_t q = *it;
                                    if (!check4DMoveOk(runCcd, dst, wS4, taskLoad4[q])) continue;
                                    const uint32_t qArr[1] = {q};
                                    const int64_t dc = deltaRawXccd(S, dst, qArr, runCcd);
                                    if (dc < bestQCut) { bestQCut = dc; bestQ1 = q; }
                                }
                                if (bestQ1 != UINT32_MAX) {
                                    Q.push_back(bestQ1);
                                } else {
                                    // Try 2-task cold swap inside [lo, hi] via bounded two-pointer scan.
                                    const std::size_t lim = std::min<std::size_t>(pool.size(), 96);
                                    std::size_t l = 0, r = lim > 0 ? lim - 1 : 0;
                                    uint32_t b1 = UINT32_MAX, b2 = UINT32_MAX;
                                    while (l < r) {
                                        const uint64_t sw = w[pool[l]] + w[pool[r]];
                                        if (sw < lo) { ++l; }
                                        else if (sw > hi) { --r; }
                                        else {
                                            Load4 wQ4 = taskLoad4[pool[l]];
                                            wQ4.add(taskLoad4[pool[r]], numDims4D);
                                            if (check4DMoveOk(runCcd, dst, wS4, wQ4)) {
                                                const uint32_t qArr[2] = {pool[l], pool[r]};
                                                const int64_t dc = deltaRawXccd(S, dst, qArr, runCcd);
                                                if (dc < bestQCut) {
                                                    bestQCut = dc;
                                                    b1 = pool[l];
                                                    b2 = pool[r];
                                                }
                                            }
                                            ++l;
                                        }
                                    }
                                    if (b1 != UINT32_MAX) { Q.push_back(b1); Q.push_back(b2); }
                                    else continue;
                                }
                            }

                            // Level 0: Exact deduplicated incident raw-xCCD cut guard.
                            const int64_t dCut = deltaRawXccd(S, dst, Q, runCcd);
                            if (static_cast<int64_t>(curRawXccd) + dCut > static_cast<int64_t>(maxRawXccd))
                                continue;

                            // Level 1: Fast witness-path screen on the K extracted paths.
                            // moveTag/moveCcd are already populated by deltaRawXccd above!
                            auto newC = [&](uint32_t x) -> uint32_t {
                                return moveTag[x] == curTag ? moveCcd[x] : ccd[x];
                            };
                            uint64_t witP1 = 0;
                            std::array<uint64_t, 16> wpT{};
                            std::array<uint16_t, 16> wpH{};
                            const std::size_t nP = curTop.paths.size();
                            for (std::size_t pi = 0; pi < nP; ++pi) {
                                const auto& p = curTop.paths[pi];
                                const auto& pl = pathLats[pi];
                                uint64_t tSum = 0;
                                uint16_t hSum = 0;
                                for (std::size_t k = 0; k < p.size(); ++k) {
                                    tSum += w[p[k]];
                                    if (k + 1 < p.size() && newC(p[k]) != newC(p[k + 1])) {
                                        tSum += pl[k];
                                        ++hSum;
                                    }
                                }
                                wpT[pi] = tSum;
                                wpH[pi] = hSum;
                                if (tSum > witP1) witP1 = tSum;
                            }
                            if (witP1 > curTop.p1) continue;
                            double wExp = 0.0, wH = 0.0;
                            for (std::size_t pi = 0; pi < nP; ++pi) {
                                const double diff = static_cast<double>(witP1 - wpT[pi]);
                                const double ew = diff > 30.0 * tau ? 0.0 : std::exp(-diff / tau);
                                wExp += ew;
                                wH += ew * static_cast<double>(wpH[pi]);
                            }
                            const double witFtau = static_cast<double>(witP1) +
                                                   tau * std::log(std::max(1e-12, wExp / static_cast<double>(nP)));
                            const double witHtau = wExp > 0.0 ? (wH / wExp) : 0.0;
                            if (witP1 == curTop.p1 && witFtau >= curTop.fTau - 0.5 && witHtau >= curTop.hTau - 0.05)
                                continue;

                            cands.push_back({std::move(S), std::move(Q), runCcd, dst, dCut, witP1, witFtau, witHtau, 0});
                        }
                    }
                }
                i = j;
            }
        }
        if (cands.empty()) break;

        std::ranges::sort(cands, [](const CandMove& a, const CandMove& b) {
            if (a.witP1 != b.witP1) return a.witP1 < b.witP1;
            if (std::abs(a.witFtau - b.witFtau) > 0.5) return a.witFtau < b.witFtau;
            if (std::abs(a.witHtau - b.witHtau) > 0.05) return a.witHtau < b.witHtau;
            if (a.dCut != b.dCut) return a.dCut < b.dCut;
            return std::pair{a.dst, a.S} < std::pair{b.dst, b.S};
        });

        // Level 2a: Exact scalar longest-path replay on top 12 shortlisted candidates.
        const std::size_t nScreen = std::min<std::size_t>(12, cands.size());
        std::vector<std::size_t> finalists;
        finalists.reserve(nScreen);
        for (std::size_t ci = 0; ci < nScreen; ++ci) {
            auto& cm = cands[ci];
            for (auto u : cm.S) ccd[u] = cm.dst;
            for (auto q : cm.Q) ccd[q] = cm.src;
            cm.scP1 = evalScalarSpan(/*withBot=*/false);
            for (auto u : cm.S) ccd[u] = cm.src;
            for (auto q : cm.Q) ccd[q] = cm.dst;
            if (cm.scP1 <= curTop.p1)
                finalists.push_back(ci);
        }
        if (finalists.empty()) break;
        std::ranges::sort(finalists, [&](std::size_t a, std::size_t b) {
            if (cands[a].scP1 != cands[b].scP1) return cands[a].scP1 < cands[b].scP1;
            if (std::abs(cands[a].witFtau - cands[b].witFtau) > 0.5) return cands[a].witFtau < cands[b].witFtau;
            return cands[a].dCut < cands[b].dCut;
        });

        // Level 2b: Full exact Top-K verification on top 4 finalists.
        std::size_t bestIdx = SIZE_MAX;
        TopKResult bestTop = curTop;
        int64_t bestCut = 0;
        const std::size_t nVerify = std::min<std::size_t>(4, finalists.size());
        for (std::size_t fi = 0; fi < nVerify; ++fi) {
            const auto ci = finalists[fi];
            const auto& cm = cands[ci];
            for (auto u : cm.S) ccd[u] = cm.dst;
            for (auto q : cm.Q) ccd[q] = cm.src;
            const auto candTop = evalTopK(/*extractPaths=*/false);
            for (auto u : cm.S) ccd[u] = cm.src;
            for (auto q : cm.Q) ccd[q] = cm.dst;
            if (isBetterTopK(candTop, cm.dCut, bestTop)) {
                bestTop = candTop;
                bestIdx = ci;
                bestCut = cm.dCut;
            }
        }
        if (bestIdx == SIZE_MAX) break;

        // Commit winning segment + optional counter-swap.
        const auto& win = cands[bestIdx];
        auto assignLeastLoadedCore = [&](uint32_t u, uint32_t newCcd) {
            const uint32_t oldCcd = ccd[u];
            const uint32_t oldP = part[u];
            ccd[u] = newCcd;
            ccdLoad[oldCcd] -= w[u];
            ccdLoad[newCcd] += w[u];
            ccdLoad4[oldCcd].sub(taskLoad4[u], numDims4D);
            ccdLoad4[newCcd].add(taskLoad4[u], numDims4D);
            partLoad[oldP] -= w[u];
            uint32_t bestCore = static_cast<uint32_t>(newCcd * B);
            for (uint32_t t = bestCore + 1; t < static_cast<uint32_t>((newCcd + 1) * B); ++t)
                if (partLoad[t] < partLoad[bestCore]) bestCore = t;
            part[u] = bestCore;
            partLoad[bestCore] += w[u];
        };
        for (auto u : win.S) assignLeastLoadedCore(u, win.dst);
        for (auto q : win.Q) assignLeastLoadedCore(q, win.src);
        curRawXccd = static_cast<std::size_t>(static_cast<int64_t>(curRawXccd) + bestCut);
        curTop = evalTopK(/*extractPaths=*/true);
        ++moves;
        if (!win.Q.empty()) ++swapMoves;
    }

    // Write final CCD/part assignments back to Dag nodes.
    for (uint32_t i = 0; i < M; ++i) {
        nodes[idxToNode[i]].ccd = ccd[i];
        nodes[idxToNode[i]].part = part[i];
    }
    if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
        const std::size_t spineLen = curTop.paths.empty() ? 0 : curTop.paths.front().size();
        std::fprintf(stderr,
                     "[mtask-dbg-spine] K=%zu moves=%zu(swaps=%zu) commSpan=%llu->%llu (-%.2f%%) spineLen=%zu xCcdHops=%zu->%zu rawXccd=%zu->%zu\n",
                     K, moves, swapMoves, static_cast<unsigned long long>(initSpan),
                     static_cast<unsigned long long>(curTop.p1),
                     initSpan > 0 ? 100.0 * static_cast<double>(initSpan - curTop.p1) / static_cast<double>(initSpan) : 0.0,
                     spineLen, initHops, curTop.p1Hops, initRawXccd, curRawXccd);
    }
}

// C2.4: Targeted Top-64 Critical-Path Blocker Early-Release Split (zero MTask schema churn!).
// Splits multi-member critical-path tasks right after their earliest externally-consumed
// critical/cross-CCD producer prefix, keeping total tasks <= 2600.
void splitCriticalBlockerTasks(const Graph& graph, const Schedule& schedule, Dag& dag,
                               const std::vector<uint64_t>& origCosts,
                               const std::vector<uint64_t>& origOptCosts,
                               const std::vector<uint64_t>& origScenCosts,
                               std::size_t threads, const MTaskPlanOptions& options,
                               bool hasGuide) {
    constexpr std::size_t kMaxTotalTasks = 2600;
    constexpr std::size_t kMaxSplits = 64;
    if (!hasGuide || dag.order.size() < 64 || dag.order.size() >= kMaxTotalTasks)
        return;
    const std::size_t splitBudget = std::min(kMaxSplits, kMaxTotalTasks - dag.order.size());
    if (splitBudget == 0) return;

    auto& nodes = dag.nodes;
    const auto n = nodes.size();
    const auto wOf = [&](NodeId u) -> uint64_t {
        return std::max<uint64_t>(1, nodes[u].scenCost > 0 ? nodes[u].scenCost : nodes[u].optCost);
    };
    dag.updateSpan();
    uint64_t maxScenSpan = 0;
    for (auto u : dag.order)
        maxScenSpan = std::max(maxScenSpan, nodes[u].scenDistTop + wOf(u) + nodes[u].scenDistTail);
    if (maxScenSpan == 0) return;

    // Map each original node -> owning cluster and position within cluster.members.
    std::vector<NodeId> ownerOf(n, noNode);
    std::vector<uint32_t> posInCluster(n, 0);
    for (auto u : dag.order) {
        const auto& mem = nodes[u].members;
        for (uint32_t i = 0; i < mem.size(); ++i) {
            ownerOf[mem[i]] = u;
            posInCluster[mem[i]] = i;
        }
    }

    // For each cluster, record the earliest member index whose output feeds an external
    // cross-CCD or critical successor task.
    const uint64_t critThresh = maxScenSpan * 85 / 100;
    std::vector<uint32_t> bestCutPos(n, UINT32_MAX);
    std::vector<uint64_t> bestCutScore(n, 0);
    auto considerEdge = [&](NodeId origSrc, NodeId origDst) {
        if (origSrc >= n || origDst >= n) return;
        const NodeId u = ownerOf[origSrc];
        const NodeId v = ownerOf[origDst];
        if (u == noNode || v == noNode || u == v) return;
        if (nodes[u].eventClass != EventClass::FastClock || nodes[u].members.size() < 4) return;
        const bool isXccd = nodes[u].ccd != nodes[v].ccd;
        const uint64_t vSpan = nodes[v].scenDistTop + wOf(v) + nodes[v].scenDistTail;
        if (!isXccd && vSpan < critThresh) return;
        const uint32_t pos = posInCluster[origSrc];
        const std::size_t mSize = nodes[u].members.size();
        if (pos + 1 >= mSize || (pos + 1) * 10 > mSize * 7) return;
        const uint64_t sc = vSpan + (isXccd ? 5000 : 0);
        if (sc > bestCutScore[u] || (sc == bestCutScore[u] && pos < bestCutPos[u])) {
            bestCutScore[u] = sc;
            bestCutPos[u] = pos;
        }
    };
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode) continue;
        for (auto dst : row.consumers) considerEdge(row.producer, dst);
    }
    for (const auto& st : schedule.states) {
        for (auto r : st.readers)
            for (auto w : st.writers)
                considerEdge(r, w);
    }

    // Guard critical-path DAG depth on C >= 4: never split a task on a path that would push
    // emitted DAG depth past 24 (preserving shallow <= 24 wave depth while releasing blockers!).
    const bool guardDepth24 = (options.coresPerCcd > 0 && threads / options.coresPerCcd >= 4);
    std::vector<uint32_t> downHeight(n, 0);
    uint32_t curMaxLevel = 0;
    if (guardDepth24) {
        for (auto it = dag.order.rbegin(); it != dag.order.rend(); ++it) {
            const auto u = *it;
            curMaxLevel = std::max<uint32_t>(curMaxLevel, static_cast<uint32_t>(nodes[u].level));
            for (auto v : nodes[u].succ)
                downHeight[u] = std::max(downHeight[u], downHeight[v] + 1);
        }
    }
    const std::size_t effSplitBudget = ((guardDepth24 && curMaxLevel >= 18) ||
                                        (options.coresPerCcd > 0 && threads / options.coresPerCcd == 2))
        ? std::min<std::size_t>(splitBudget, 32)
        : splitBudget;

    struct SplitCand {
        uint64_t score;
        NodeId u;
        uint32_t cutPos;
    };
    std::vector<SplitCand> cands;
    for (auto u : dag.order) {
        if (bestCutPos[u] == UINT32_MAX) continue;
        if (guardDepth24 && nodes[u].level + downHeight[u] + 4 > 24) continue;
        const auto& mem = nodes[u].members;
        uint64_t prefScen = 0, suffScen = 0;
        for (uint32_t i = 0; i < mem.size(); ++i) {
            const uint64_t mw = origScenCosts[mem[i]];
            if (i <= bestCutPos[u]) prefScen += mw;
            else suffScen += mw;
        }
        // Only split when releasing prefix early saves meaningful downstream wait (>= 30% suffix, >= 200t).
        if (suffScen < 200 || suffScen * 10 < (prefScen + suffScen) * 3) continue;
        const uint64_t uSpan = nodes[u].scenDistTop + wOf(u) + nodes[u].scenDistTail;
        if (uSpan < critThresh) continue;
        cands.push_back({suffScen + (bestCutScore[u] / 4), u, bestCutPos[u]});
    }
    if (cands.empty()) return;
    std::ranges::sort(cands, [](const SplitCand& a, const SplitCand& b) {
        return a.score != b.score ? a.score > b.score : a.u < b.u;
    });
    if (cands.size() > effSplitBudget) cands.resize(effSplitBudget);

    std::unordered_map<NodeId, uint32_t> splitAt;
    for (const auto& c : cands) splitAt[c.u] = c.cutPos;

    Ids newOwner(n, noNode);
    std::vector<Cluster> next(n);
    std::size_t actualSplits = 0;
    for (auto u : dag.order) {
        const auto& item = nodes[u];
        const auto it = splitAt.find(u);
        if (it == splitAt.end()) {
            auto& grp = next[u];
            grp.part = item.part;
            grp.ccd = item.ccd;
            grp.eventClass = item.eventClass;
            grp.hasWrite = item.hasWrite;
            grp.coldSystemTask = item.coldSystemTask;
            grp.criticalComb = item.criticalComb;
            grp.ccdLocked = item.ccdLocked;
            grp.cost = item.cost;
            grp.optCost = item.optCost;
            grp.scenCost = item.scenCost;
            grp.members = item.members;
            for (auto m : item.members) newOwner[m] = u;
            continue;
        }
        const uint32_t cut = it->second;
        const NodeId firstId = item.members.front();
        const NodeId secondId = item.members[cut + 1];
        for (uint32_t i = 0; i < item.members.size(); ++i) {
            const auto m = item.members[i];
            const NodeId dst = (i <= cut) ? firstId : secondId;
            newOwner[m] = dst;
            auto& grp = next[dst];
            grp.part = item.part;
            grp.ccd = item.ccd;
            grp.eventClass = item.eventClass;
            grp.hasWrite = item.hasWrite;
            grp.coldSystemTask = item.coldSystemTask;
            grp.criticalComb = item.criticalComb;
            grp.ccdLocked = item.ccdLocked;
            grp.cost += origCosts[m];
            grp.optCost += origOptCosts[m];
            grp.scenCost += origScenCosts[m];
            grp.members.push_back(m);
        }
        ++actualSplits;
    }
    visitEdges(graph, schedule, [](NodeId) { return true; }, [&](NodeId source, NodeId dest, std::size_t) {
        if (newOwner[source] != newOwner[dest]) next[newOwner[source]].succ.push_back(newOwner[dest]);
    });
    dag.nodes.swap(next);
    dag.rebuild();
    if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
        std::fprintf(stderr, "[mtask-dbg-split-blockers] splits=%zu tasks=%zu (budget=%zu)\n",
                     actualSplits, dag.order.size(), splitBudget);
    }
}


void coarsen(const Graph& graph, Dag& dag, const Schedule& schedule, uint64_t total,
             const guide::Model* model, const MTaskPlanOptions& options,
             PlacementMode& placementMode, std::vector<SpanAuditStage>& spanAudit,
             ScenarioBaseWeights& scenAudit) {
    const bool hasGuide = model && model->sampleCount() > 0;
    const bool isHier = placementMode == PlacementMode::HierarchicalKm1;
    const bool isSingleCcd = placementMode == PlacementMode::SingleCcdKm1;
    const bool largeSingleCcd = isSingleCcd && dag.order.size() >= 16384;
    const std::size_t numCcdsHier = (isHier && options.coresPerCcd > 0)
        ? std::max<std::size_t>(1, schedule.simThreads / options.coresPerCcd)
        : 1;
    const std::size_t defaultTarget = isHier
        ? (dag.order.size() >= 4096
               ? std::clamp<std::size_t>((numCcdsHier == 2 ? 64 : 96) * schedule.simThreads, 64, 2048)
               : std::clamp<std::size_t>(32 * schedule.simThreads, 64, 2048))
        : (largeSingleCcd
               ? std::clamp<std::size_t>(128 * schedule.simThreads, 256, 1024)
               : 32 * schedule.simThreads);
    const auto target = options.targetTasks > 0 ? options.targetTasks : defaultTarget;
    const bool large = dag.order.size() > 16 * target;
    // Limit refinement on graphs with few boxes.
    const auto buckets = options.targetTasks > 0
        ? std::max<std::size_t>(1, target)
        : (largeSingleCcd
               ? target
               : (isHier ? std::clamp(dag.order.size() / 16, target / 2, target)
                         : std::clamp(dag.order.size() / 16, target / 2, target * 3 / 2)));
    const auto cap = std::max<uint64_t>(1, total / buckets);
    uint64_t rawCP = 0, rawOptCP = 0, totalOpt = 0, rawScenCP = 0, totalScen = 0;
    for (auto u : dag.order) {
        rawCP = std::max(rawCP, dag.nodes[u].distTop + dag.nodes[u].cost + dag.nodes[u].distTail);
        rawOptCP = std::max(rawOptCP, dag.nodes[u].optDistTop + dag.nodes[u].optCost + dag.nodes[u].optDistTail);
        rawScenCP = std::max(rawScenCP, dag.nodes[u].scenDistTop + dag.nodes[u].scenCost + dag.nodes[u].scenDistTail);
        totalOpt += dag.nodes[u].optCost;
        totalScen += dag.nodes[u].scenCost;
    }
    const auto cpCap = large
        ? std::max(rawCP * 2, total / std::max<uint64_t>(1, 7 * (schedule.simThreads - 1) / 2))
        : UINT64_MAX / 4;
    // Protect dynamic W/CP tightly on 64T (C>=4) while allowing clean chain contraction on 16T (C==2).
    const std::size_t optCpDiv = (numCcdsHier == 2) ? 2 : 4;
    const auto optCpCap = (large && hasGuide)
        ? (largeSingleCcd
               ? std::max<uint64_t>(rawOptCP * 2, totalOpt / std::max<std::size_t>(1, 4 * schedule.simThreads))
               : std::max<uint64_t>(rawOptCP + std::max<uint64_t>(1, rawOptCP / 10),
                                    totalOpt / std::max<std::size_t>(1, optCpDiv * schedule.simThreads)))
        : UINT64_MAX / 4;
    // C2.2: Protect multi-scenario (mean + p95) critical path from 2x coarsening blowup!
    const bool hasScen = hasGuide && scenAudit.K >= 2 && rawScenCP > 0;
    const auto scenCpCap = (large && hasScen)
        ? std::max<uint64_t>(rawScenCP * 130 / 100, totalScen / std::max<std::size_t>(1, schedule.simThreads))
        : UINT64_MAX / 4;
    const auto& nodes = dag.nodes;
    // W4.3 Level-1: tag only the top <= 128 genuinely hot pure-combinational CP producers
    // (>= 96% of rawOptCP, optCost >= 250) on multi-CCD builds so coarsening never locks cold boxes.
    const bool dbgCoarsen = [] {
        const char* s = std::getenv("GRHSIM_MTASK_DEBUG");
        return s && s[0] == '1';
    }();
    std::size_t critCombCount = 0;
    if (isHier && hasGuide && rawOptCP > 0) {
        const uint64_t critThresh = rawOptCP * 96 / 100;
        std::vector<NodeId> critCands;
        for (auto u : dag.order) {
            if (dag.nodes[u].eventClass == EventClass::FastClock && !dag.nodes[u].hasWrite &&
                !dag.nodes[u].succ.empty() && dag.nodes[u].optCost >= 250 &&
                dag.nodes[u].optDistTop + dag.nodes[u].optCost + dag.nodes[u].optDistTail >= critThresh) {
                critCands.push_back(u);
            }
        }
        if (critCands.size() > 128) {
            std::ranges::nth_element(critCands, critCands.begin() + 128, [&](NodeId a, NodeId b) {
                if (dag.nodes[a].optCost != dag.nodes[b].optCost)
                    return dag.nodes[a].optCost > dag.nodes[b].optCost;
                return a < b;
            });
            critCands.resize(128);
        }
        for (auto u : critCands) {
            dag.nodes[u].criticalComb = true;
            ++critCombCount;
        }
    }
    if (dbgCoarsen) {
        std::fprintf(stderr,
                     "[mtask-dbg-coarsen] mode=%s init=%zu target=%zu cap=%llu rawCP=%llu cpCap=%llu rawOptCP=%llu optCpCap=%llu totalOpt=%llu critComb=%zu\n",
                     std::string(placementModeName(placementMode)).c_str(),
                     dag.order.size(), target, static_cast<unsigned long long>(cap),
                     static_cast<unsigned long long>(rawCP), static_cast<unsigned long long>(cpCap),
                     static_cast<unsigned long long>(rawOptCP), static_cast<unsigned long long>(optCpCap),
                     static_cast<unsigned long long>(totalOpt), critCombCount);
    }

    if (isHier) {
        if (!placeHierarchicalKm1(graph, schedule, dag, schedule.simThreads, model, options, nullptr, &scenAudit))
            placementMode = PlacementMode::LegacyFallback;
    }
    if (placementMode == PlacementMode::LegacyFallback)
        placeLegacy(dag, schedule.simThreads, total);

    const bool lockCcd = placementMode == PlacementMode::HierarchicalKm1;
    const bool lockPart = placementMode == PlacementMode::HierarchicalKm1 ||
                          placementMode == PlacementMode::SingleCcdKm1;
    uint64_t topTotalCost = 0;
    std::size_t nonTopNodes = 0;
    for (auto u : dag.order) {
        if (nodes[u].eventClass == EventClass::Top) topTotalCost += nodes[u].cost;
        else ++nonTopNodes;
    }
    const bool pinnedTopCcd0 = lockCcd && topTotalCost > 0 && nonTopNodes >= schedule.simThreads;
    const uint64_t topCap = pinnedTopCcd0
        ? std::min(cap, std::max<uint64_t>(1, topTotalCost / std::max<std::size_t>(1, 2 * options.coresPerCcd)))
        : cap;


    // A whole connected component in a two-level band is convex. Excluded
    // hubs can only be sources or sinks within that band, so cannot relay
    // between two components. Never contract a partial component; reject any
    // band component that spans multiple CCDs or multiple EventClasses.
    const auto pack = [&](std::size_t parity) {
        contract(dag, target, cap, cpCap, lockCcd, [&](auto join) {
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
                uint64_t optW = 0, gOptTop = 0, gOptTail = 0;
                uint64_t scenW = 0, gScenTop = 0, gScenTail = 0;
                const auto baseCcd = nodes[u].ccd;
                const auto baseClass = nodes[u].eventClass;
                bool mixedCcd = false;
                bool mixedClass = false;
                bool hasIsoTop = false;
                bool hasCritComb = false;
                bool hasAnyWrite = false;
                for (std::size_t i = 0; i < group.size(); ++i) {
                    const auto v = group[i];
                    weight += nodes[v].cost;
                    gTop = std::max(gTop, nodes[v].distTop);
                    gTail = std::max(gTail, nodes[v].distTail);
                    optW += nodes[v].optCost;
                    gOptTop = std::max(gOptTop, nodes[v].optDistTop);
                    gOptTail = std::max(gOptTail, nodes[v].optDistTail);
                    scenW += nodes[v].scenCost;
                    gScenTop = std::max(gScenTop, nodes[v].scenDistTop);
                    gScenTail = std::max(gScenTail, nodes[v].scenDistTail);
                    mixedCcd |= (nodes[v].ccd != baseCcd);
                    mixedClass |= (nodes[v].eventClass != baseClass);
                    hasIsoTop |= nodes[v].isolatedTopCall;
                    hasCritComb |= nodes[v].criticalComb;
                    hasAnyWrite |= nodes[v].hasWrite;
                    for (auto w : neighbors(v)) {
                        if (seen[w] || neighbors(w).size() > maxDegree) continue;
                        const auto [low, high] = std::minmax(nodes[v].level, nodes[w].level);
                        if (low + 1 != high) continue;
                        seen[w] = true;
                        group.push_back(w);
                    }
                }
                const bool isPinnedTop = pinnedTopCcd0 && baseClass == EventClass::Top;
                const auto groupCap = isPinnedTop ? topCap : cap;
                if (hasIsoTop || (hasCritComb && hasAnyWrite) || mixedClass || (lockCcd && mixedCcd) ||
                    group.size() <= 1 || weight > groupCap ||
                    (!isPinnedTop && (gTop + weight + gTail > cpCap || gOptTop + optW + gOptTail > optCpCap ||
                                      gScenTop + scenW + gScenTail > scenCpCap)) ||
                    group.size() - 1 > remaining)
                    continue;
                remaining -= group.size() - 1;
                for (std::size_t i = 1; i < group.size(); ++i) join(group[i], u);
            }
        }, optCpCap, topCap, scenCpCap);
    };
    const auto stitch = [&](std::size_t parity = 0, uint64_t stitchCap = 0) {
        const auto effStitchCap = stitchCap > 0 ? stitchCap : cap;
        contract(dag, target, effStitchCap, cpCap, lockCcd, [&](auto join) {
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
                        nodes[parent].eventClass != nodes[v].eventClass || nodes[u].eventClass != nodes[v].eventClass ||
                        (lockCcd && (nodes[parent].ccd != nodes[v].ccd || nodes[u].ccd != nodes[v].ccd)) ||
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
        }, optCpCap, topCap, scenCpCap);
    };
    for (bool sameEvent : {true, false}) {
        for (bool forward : {false, true}) {
            contract(dag, target, cap, cpCap, lockCcd, [&](auto join) {
                for (std::size_t i = 0; i < dag.order.size(); ++i) {
                    const auto u = dag.order[forward ? i : dag.order.size() - i - 1];
                    const auto& neighbors = forward ? nodes[u].pred : nodes[u].succ;
                    if (neighbors.size() != 1)
                        continue;
                    const auto v = neighbors.front();
                    if (lockPart && nodes[u].part != nodes[v].part)
                        continue;
                    if (!sameEvent || schedule.nodes[u].snEvent == schedule.nodes[v].snEvent)
                        join(u, v);
                }
            }, optCpCap, topCap, scenCpCap);
        }
        pack(0);
        pack(1);
        stitch();
    }
    contract(dag, target, cap, cpCap, lockCcd, [&](auto join) {
        using Signature = std::tuple<uint8_t, std::size_t, std::size_t, Ids, Ids>;
        std::unordered_map<Signature, NodeId, slang::hash<Signature>> siblings;
        for (auto u : dag.order) {
            const std::size_t ccdKey = lockCcd ? nodes[u].ccd : 0;
            const std::size_t partKey = lockPart ? nodes[u].part : 0;
            auto [it, fresh] = siblings.try_emplace(
                Signature{nodes[u].eventClass, ccdKey, partKey, nodes[u].pred, nodes[u].succ}, u);
            if (!fresh && !join(u, it->second))
                it->second = u;
        }
    }, optCpCap, topCap, scenCpCap);
    stitch(1);
    spanAudit.push_back(captureSpanAudit("after_initial_sweeps", dag, scenAudit));
    // Equal-level bucket coarsening: preserves xCCD% and pure Top/Sparse separation
    // while consolidating tiny/cold tasks without merging hot CP tasks together.
    // Fix 0: Adaptive span caps anchored to curMaxScenSpan + quantized scenTopBand sort
    // eliminate the 16T bucketScenCpCap cliff (5,195 -> ~1,000 tasks) while keeping 64T CP tight.
    const auto bucketEqualLevel = [&](uint64_t bucketCap, std::size_t div, bool lockPart = true,
                                      uint64_t maxBucketOptCost = UINT64_MAX / 4,
                                      bool coldOnlyRelaxSpan = false) {
        uint64_t curMaxOptSpan = 0, curMaxScenSpan = 0;
        for (auto u : dag.order) {
            if (nodes[u].eventClass == EventClass::FastClock) {
                curMaxOptSpan = std::max(curMaxOptSpan,
                                         nodes[u].optDistTop + nodes[u].optCost + nodes[u].optDistTail);
                curMaxScenSpan = std::max(curMaxScenSpan,
                                          nodes[u].scenDistTop + nodes[u].scenCost + nodes[u].scenDistTail);
            }
        }
        const auto bucketOptCpCap = (coldOnlyRelaxSpan || optCpCap >= UINT64_MAX / 8)
            ? UINT64_MAX / 4
            : std::max(optCpCap + std::max<uint64_t>(1, optCpCap / 10),
                       curMaxOptSpan + std::max<uint64_t>(1, curMaxOptSpan * 15 / 100));
        const auto bucketScenCpCap = (coldOnlyRelaxSpan || scenCpCap >= UINT64_MAX / 8)
            ? UINT64_MAX / 4
            : std::max(scenCpCap + std::max<uint64_t>(1, scenCpCap / 10),
                       curMaxScenSpan + std::max<uint64_t>(1, curMaxScenSpan * 15 / 100));
        const uint64_t maxBucketScenCost = hasScen
            ? std::max<uint64_t>(2048, totalScen / std::max<std::size_t>(1, target / 2))
            : UINT64_MAX / 4;
        const uint64_t contractCap = numCcdsHier >= 4 ? (bucketCap * 2) : bucketCap;
        contract(dag, target, contractCap, UINT64_MAX / 4, lockCcd, [&](auto join) {
            Ids sorted = dag.order;
            if (sorted.empty()) return;
            // Per-CCD adaptive static cap scaling on C >= 4 so dense hot CCDs keep fine-grained
            // parallelism (no <150-task / <15-lane starvation) while cold CCDs consolidate cleanly.
            std::vector<uint64_t> ccdScalePct(numCcdsHier, 100);
            if (numCcdsHier >= 4) {
                std::vector<uint64_t> cStat(numCcdsHier, 0);
                uint64_t totFastStat = 0;
                for (auto u : sorted) {
                    if (nodes[u].eventClass == EventClass::FastClock && nodes[u].ccd < numCcdsHier) {
                        cStat[nodes[u].ccd] += nodes[u].cost;
                        totFastStat += nodes[u].cost;
                    }
                }
                const uint64_t meanFastStat = std::max<uint64_t>(1, totFastStat / numCcdsHier);
                for (std::size_t c = 0; c < numCcdsHier; ++c)
                    ccdScalePct[c] = std::clamp<uint64_t>((cStat[c] * 100) / meanFastStat, 65, 130);
            }
            Ids height(nodes.size());
            for (auto it = dag.order.rbegin(); it != dag.order.rend(); ++it)
                for (auto v : nodes[*it].succ)
                    height[*it] = std::max(height[*it], height[v] + 1);
            const auto maxLevel = nodes[sorted.back()].level;
            std::vector<uint64_t> levelCap(maxLevel + 1);
            std::vector<std::size_t> width(maxLevel + 1);
            for (auto u : sorted) {
                ++width[nodes[u].level];
                levelCap[nodes[u].level] += nodes[u].cost;
            }
            for (auto& cost : levelCap)
                cost = std::min(bucketCap, std::max<uint64_t>(64, cost / div));
            const auto isHotSpan = [&](NodeId u) {
                if (!large || (pinnedTopCcd0 && nodes[u].eventClass == EventClass::Top))
                    return false;
                if (hasScen && curMaxScenSpan > 0 && nodes[u].scenCost >= 500 &&
                    nodes[u].scenDistTop + nodes[u].scenCost + nodes[u].scenDistTail >= curMaxScenSpan * 92 / 100)
                    return true;
                if (hasGuide && curMaxOptSpan > 0) {
                    return nodes[u].optCost >= 250 &&
                           nodes[u].optDistTop + nodes[u].optCost + nodes[u].optDistTail >= curMaxOptSpan * 95 / 100;
                }
                return nodes[u].distTop + nodes[u].cost + nodes[u].distTail >= cpCap * 3 / 4;
            };
            const auto scenTopBand = [&](NodeId u) -> uint32_t {
                if (!hasScen || curMaxScenSpan == 0 || nodes[u].eventClass != EventClass::FastClock)
                    return 0u;
                return static_cast<uint32_t>(std::min<uint64_t>(7, (nodes[u].scenDistTop * 8) / curMaxScenSpan));
            };
            // Phase-6 P6C.3b (Astra P1): 96-bit OR+POPCNT activity-correlated wake cover in
            // bucketEqualLevel() — isolates dead nodes from live buckets and packs correlated-wake
            // supernodes together to minimize wake-waste W_waste across all 96 scenarios!
            struct WakeMask {
                uint64_t lo = 0;
                uint64_t hi = 0;
                uint32_t pop = 0;
            };
            const bool useWakeCover = isHier && hasScen && scenAudit.K >= 2 && !scenAudit.dur.empty() &&
                [&] {
                    if (const char* s = std::getenv("GRHSIM_WAKE_MASK_BUCKET"); s && s[0] != '\0')
                        return s[0] != '0';
                    return true;
                }();
            const std::size_t kOpenPool = [&] {
                if (const char* s = std::getenv("GRHSIM_WAKE_MASK_POOL"); s && s[0] != '\0') {
                    char* end = nullptr;
                    const auto v = std::strtoull(s, &end, 10);
                    if (end && end != s && v >= 1 && v <= 8) return static_cast<std::size_t>(v);
                }
                return std::size_t{2};
            }();
            std::vector<WakeMask> wakeOf;
            if (useWakeCover) {
                wakeOf.resize(nodes.size());
                const std::size_t Kcov = std::min<std::size_t>(scenAudit.K, 128);
                for (auto u : sorted) {
                    uint64_t mLo = 0, mHi = 0;
                    for (auto member : nodes[u].members) {
                        if (member >= scenAudit.numOrig) continue;
                        const uint32_t* row = scenAudit.dur.data() + static_cast<std::size_t>(member) * scenAudit.K;
                        for (std::size_t r = 0; r < Kcov; ++r) {
                            if (row[r] > 0) {
                                if (r < 64) mLo |= (uint64_t{1} << r);
                                else mHi |= (uint64_t{1} << (r - 64));
                            }
                        }
                    }
                    const uint32_t pop = static_cast<uint32_t>(std::popcount(mLo) + std::popcount(mHi));
                    wakeOf[u] = {mLo, mHi, pop};
                }
            }
            // Isolate dead (pop==0) from live (pop>0) while preserving structural (height[u], u)
            // locality so equal-level bucketing never shatters RTL producer/consumer adjacency!
            std::ranges::sort(sorted, {}, [&](auto u) {
                const uint8_t isDead = useWakeCover ? static_cast<uint8_t>(wakeOf[u].pop == 0 ? 1 : 0) : uint8_t{0};
                return std::tuple{nodes[u].level, nodes[u].eventClass, nodes[u].ccd,
                                  lockPart ? nodes[u].part : std::size_t{0},
                                  isHotSpan(u), scenTopBand(u), isDead, height[u], u};
            });
            struct OpenBucket {
                NodeId root = noNode;
                bool hot = false;
                std::size_t count = 0;
                uint64_t cost = 0;
                uint64_t optCost = 0;
                uint64_t scenCost = 0;
                WakeMask mask{};
            };
            std::vector<OpenBucket> pool;
            pool.reserve(kOpenPool);
            for (auto u : sorted) {
                const auto level = nodes[u].level;
                const bool uHot = isHotSpan(u);
                if (coldOnlyRelaxSpan && uHot) {
                    pool.clear();
                    continue;
                }
                const bool isPinnedTop = pinnedTopCcd0 && nodes[u].eventClass == EventClass::Top;
                const uint64_t scaledLevelCap = (numCcdsHier >= 4 && nodes[u].ccd < numCcdsHier)
                    ? std::max<uint64_t>(64, (levelCap[level] * ccdScalePct[nodes[u].ccd]) / 100)
                    : levelCap[level];
                const auto effCap = isPinnedTop
                    ? std::min(bucketCap, topCap)
                    : (uHot ? std::max<uint64_t>(64, scaledLevelCap / 4) : scaledLevelCap);
                // Reset open pool whenever the strict grouping key changes.
                if (!pool.empty()) {
                    const NodeId ref = pool.front().root;
                    if (nodes[ref].level != level || nodes[ref].eventClass != nodes[u].eventClass ||
                        (lockCcd && nodes[ref].ccd != nodes[u].ccd) ||
                        (lockPart && nodes[ref].part != nodes[u].part) || pool.front().hot != uHot) {
                        pool.clear();
                    }
                }
                const WakeMask uMask = useWakeCover ? wakeOf[u] : WakeMask{};
                std::size_t bestIdx = SIZE_MAX;
                uint64_t bestWaste = UINT64_MAX;
                for (std::size_t bi = 0; bi < pool.size(); ++bi) {
                    const auto& b = pool[bi];
                    const bool full = !isPinnedTop && levelCap[level] == 64 && b.count * div >= width[level];
                    const bool optFull = !isPinnedTop && hasGuide &&
                                         b.optCost + nodes[u].optCost > maxBucketOptCost;
                    const bool scenFull = !isPinnedTop && hasScen &&
                                          b.scenCost + nodes[u].scenCost > maxBucketScenCost;
                    if (full || optFull || scenFull || b.cost + nodes[u].cost > effCap) continue;
                    // Never mix dead (pop==0) into live (pop>0) buckets when wake cover is active!
                    if (useWakeCover && ((b.mask.pop == 0) != (uMask.pop == 0))) continue;
                    uint64_t waste = 0;
                    if (useWakeCover) {
                        const uint64_t mPop = static_cast<uint64_t>(
                            std::popcount(b.mask.lo | uMask.lo) + std::popcount(b.mask.hi | uMask.hi));
                        const uint64_t mergedTerm = mPop * (b.cost + nodes[u].cost);
                        const uint64_t sepTerm = static_cast<uint64_t>(b.mask.pop) * b.cost +
                                                 static_cast<uint64_t>(uMask.pop) * nodes[u].cost;
                        waste = mergedTerm > sepTerm ? (mergedTerm - sepTerm) : 0;
                    }
                    if (waste <= bestWaste) {
                        bestWaste = waste;
                        bestIdx = bi;
                    }
                }
                bool mergedOk = false;
                if (bestIdx != SIZE_MAX && join(u, pool[bestIdx].root)) {
                    auto& b = pool[bestIdx];
                    ++b.count;
                    b.cost += nodes[u].cost;
                    b.optCost += nodes[u].optCost;
                    b.scenCost += nodes[u].scenCost;
                    if (useWakeCover) {
                        b.mask.lo |= uMask.lo;
                        b.mask.hi |= uMask.hi;
                        b.mask.pop = static_cast<uint32_t>(std::popcount(b.mask.lo) + std::popcount(b.mask.hi));
                    }
                    mergedOk = true;
                }
                if (!mergedOk) {
                    OpenBucket nb{u, uHot, 1, nodes[u].cost, nodes[u].optCost, nodes[u].scenCost, uMask};
                    if (pool.size() < (useWakeCover ? kOpenPool : std::size_t{1})) {
                        pool.push_back(nb);
                    } else {
                        // Evict the fullest open bucket slot.
                        std::size_t evict = 0;
                        for (std::size_t bi = 1; bi < pool.size(); ++bi)
                            if (pool[bi].cost > pool[evict].cost) evict = bi;
                        pool[evict] = nb;
                    }
                }
            }
        }, bucketOptCpCap, topCap, bucketScenCpCap);
    };
    bucketEqualLevel(cap, 2 * schedule.simThreads, /*lockPart=*/true);
    if (dbgCoarsen) {
        const auto ml = dag.order.empty() ? 0 : nodes[dag.order.back()].level;
        std::fprintf(stderr, "[mtask-dbg-coarsen] after_bkt1=%zu maxLevel=%zu\n", dag.order.size(), ml);
    }
    stitch(0);
    spanAudit.push_back(captureSpanAudit("after_bkt1", dag, scenAudit));
    if (dbgCoarsen) {
        const auto ml = dag.order.empty() ? 0 : nodes[dag.order.back()].level;
        std::fprintf(stderr, "[mtask-dbg-coarsen] after_st0=%zu maxLevel=%zu\n", dag.order.size(), ml);
    }
    // Extra strictly part-locked & eventClass-locked pass if still above target:
    // merges tiny same-core same-class boxes without breaking core balance or xCCD%.
    if (lockPart && dag.order.size() > target) {
        const auto partCap = std::max(cap * 3 / 2, total / std::max<std::size_t>(1, target));
        for (bool forward : {false, true}) {
            contract(dag, target, partCap, cpCap, lockCcd, [&](auto join) {
                for (std::size_t i = 0; i < dag.order.size(); ++i) {
                    const auto u = dag.order[forward ? i : dag.order.size() - i - 1];
                    const auto& neighbors = forward ? nodes[u].pred : nodes[u].succ;
                    if (neighbors.size() != 1)
                        continue;
                    const auto v = neighbors.front();
                    if (nodes[u].part == nodes[v].part)
                        join(u, v);
                }
            }, optCpCap, topCap, scenCpCap);
        }
        const std::size_t bkt2Div = largeSingleCcd
            ? std::max<std::size_t>(1, schedule.simThreads)
            : std::max<std::size_t>(1, schedule.simThreads / 4);
        bucketEqualLevel(partCap, bkt2Div, /*lockPart=*/true);
        if (dbgCoarsen) {
            const auto ml = dag.order.empty() ? 0 : nodes[dag.order.back()].level;
            std::fprintf(stderr, "[mtask-dbg-coarsen] after_bkt2=%zu maxLevel=%zu partCap=%llu\n",
                         dag.order.size(), ml, static_cast<unsigned long long>(partCap));
        }
        stitch(1, partCap);
        stitch(0, partCap);
        // Fix 0 hard-bounded cold fallback: guarantees 16T stays in [900, 1400] and 64T <= 2600
        // even under extreme perturbation, without ever merging hot critical-path nodes.
        if (dag.order.size() > std::max<std::size_t>(target * 2, 1024)) {
            bucketEqualLevel(partCap, std::max<std::size_t>(1, bkt2Div / 2), /*lockPart=*/true,
                             UINT64_MAX / 4, /*coldOnlyRelaxSpan=*/true);
            stitch(1, partCap);
            stitch(0, partCap);
            if (dbgCoarsen) {
                const auto ml = dag.order.empty() ? 0 : nodes[dag.order.back()].level;
                std::fprintf(stderr, "[mtask-dbg-coarsen] after_cold_fallback=%zu maxLevel=%zu\n",
                             dag.order.size(), ml);
            }
        }
        if (dbgCoarsen) {
            const auto ml = dag.order.empty() ? 0 : nodes[dag.order.back()].level;
            std::size_t hotCnt = 0, tinyCnt = 0, ccdNodeCnt[8] = {}, ccdStaticCost[8] = {};
            for (auto u : dag.order) {
                if (nodes[u].eventClass == EventClass::FastClock) {
                    if (nodes[u].ccd < 8) { ++ccdNodeCnt[nodes[u].ccd]; ccdStaticCost[nodes[u].ccd] += nodes[u].cost; }
                    if (nodes[u].cost < 64) ++tinyCnt;
                    if (hasGuide && optCpCap < UINT64_MAX / 8 &&
                        nodes[u].optDistTop + nodes[u].optCost + nodes[u].optDistTail >= optCpCap * 7 / 8)
                        ++hotCnt;
                }
            }
            std::fprintf(stderr,
                         "[mtask-dbg-coarsen] final=%zu maxLevel=%zu hotSpan=%zu tiny64=%zu ccdCnt=[%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu] ccdStat=[%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu]\n",
                         dag.order.size(), ml, hotCnt, tinyCnt,
                         ccdNodeCnt[0], ccdNodeCnt[1], ccdNodeCnt[2], ccdNodeCnt[3],
                         ccdNodeCnt[4], ccdNodeCnt[5], ccdNodeCnt[6], ccdNodeCnt[7],
                         ccdStaticCost[0], ccdStaticCost[1], ccdStaticCost[2], ccdStaticCost[3],
                         ccdStaticCost[4], ccdStaticCost[5], ccdStaticCost[6], ccdStaticCost[7]);
        }
    }
}

void recomputeSnEventsAfterNba(const Graph& graph, Schedule& schedule) {
    const auto identities = collectDetectorIdentities(graph);
    auto analysis = analyzeEvents(graph, schedule.cones, &identities);
    const auto operations = graph.operations();
    const auto maxOpIndex = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<NodeId> owners(static_cast<std::size_t>(maxOpIndex) + 1, noNode);
    std::vector<OperationId> nbaStates(static_cast<std::size_t>(maxOpIndex) + 1);
    std::vector<OperationId> firstEffect(schedule.nodes.size());
    std::vector<EventId> nodeEvents(schedule.nodes.size(), emptyEvent);
    std::vector<std::pair<std::size_t, EventId>> mixedEvents;

    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        for (const auto op : schedule.nodes[node].members) {
            owners[op.index] = node;
            const auto* events = analysis.find(op);
            if (!events || events->selfEvent == emptyEvent)
                continue;
            if (!firstEffect[node]) {
                firstEffect[node] = op;
                nodeEvents[node] = events->selfEvent;
            } else if (nodeEvents[node] != events->selfEvent) {
                mixedEvents.emplace_back(node, events->selfEvent);
            }
        }
    }
    analysis.joinEvents(mixedEvents, nodeEvents);
    for (const auto& state : schedule.states)
        for (const auto op : state.nba)
            nbaStates[op.index] = state.declaration;

    std::vector<std::vector<NodeId>> readers(schedule.nodes.size());
    std::vector<std::pair<std::size_t, EventId>> nbaDemand;
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        if (firstEffect[node])
            continue;
        auto& next = readers[node];
        for (const auto op : schedule.nodes[node].members) {
            const auto* events = analysis.find(op);
            if (!events || events->selfEvent != emptyEvent)
                continue;
            const bool outputLocal = isOutputPhaseRecomputable(schedule.cones, op);
            for (const auto value : graph.opResults(op)) {
                for (const auto& use : graph.valueUsers(value)) {
                    if (analysis.isComputeUse(use.operation, use.operandIndex)) {
                        const auto reader = owners[use.operation.index];
                        if (reader != noNode && reader != node)
                            next.push_back(reader);
                        if (nbaStates[use.operation.index])
                            nbaDemand.emplace_back(node, analysis.find(use.operation)->selfEvent);
                    }
                    if (analysis.outsideUserReasons(use.operation, use.operandIndex))
                        nodeEvents[node] = topEvent;
                }
                if (!outputLocal && (graph.valueIsOutput(value) ||
                    (graph.valueIsInout(value) && std::ranges::any_of(graph.inoutPorts(), [&](const auto& port) {
                        return port.out == value || port.oe == value;
                    })))) {
                    nodeEvents[node] = topEvent;
                }
            }
        }
        std::ranges::sort(next);
        next.erase(std::ranges::unique(next).begin(), next.end());
    }
    analysis.joinEvents(nbaDemand, nodeEvents);

    std::vector<std::vector<NodeId>> producers(schedule.nodes.size());
    std::vector<std::size_t> pending(schedule.nodes.size());
    std::vector<NodeId> reverseOrder;
    reverseOrder.reserve(schedule.nodes.size());
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        pending[node] = readers[node].size();
        if (pending[node] == 0)
            reverseOrder.push_back(node);
        for (const auto reader : readers[node])
            producers[reader].push_back(node);
    }
    for (std::size_t i = 0; i < reverseOrder.size(); ++i) {
        for (const auto producer : producers[reverseOrder[i]])
            if (--pending[producer] == 0)
                reverseOrder.push_back(producer);
    }
    analysis.propagateEvents(reverseOrder, nodeEvents, readers);
    if (reverseOrder.size() != schedule.nodes.size()) {
        std::vector<NodeId> cyclic;
        for (NodeId node = 0; node < schedule.nodes.size(); ++node)
            if (pending[node])
                cyclic.push_back(node);
        std::vector<EventId> previous;
        do {
            previous = nodeEvents;
            analysis.propagateEvents(cyclic, nodeEvents, readers);
        } while (nodeEvents != previous);
    }
    for (NodeId node = 0; node < schedule.nodes.size(); ++node)
        schedule.nodes[node].snEvent = analysis.event(nodeEvents[node]);
}

} // namespace

bool solveOuterCcdPlacement(const OuterCcdSolveInput& input,
                            std::vector<uint32_t>& ccdOfNode,
                            VectorBalanceStats* outStats) {
    if (!hasMtKaHyPar() || input.ccdCount < 2 || input.vertexCount < input.ccdCount)
        return false;
    std::string err;
    auto ccdOpt = partitionHypergraphKm1Impl(
        input.vertexCount, input.offsets, input.pins, input.edgeWeights, input.vertexWeights,
        input.ccdCount, input.imbalance, /*seed=*/0, input.solverThreads, err);
    if (!ccdOpt)
        return false;
    ccdOfNode = std::move(*ccdOpt);
    if (input.loads.size() == input.vertexCount && input.staticCosts.size() == input.vertexCount) {
        VectorBalanceConfig cfg;
        cfg.targetRatio = input.targetRatio;
        cfg.maxStaticRatio = 2.50;
        cfg.maxKm1Growth = 1.05;
        cfg.maxPasses = 4;
        cfg.maxTotalMoves = 2048;
        const auto st = refineCcdBalance4D(
            input.vertexCount, input.ccdCount, input.offsets, input.pins, input.edgeWeights,
            input.loads, input.numDims, input.staticCosts, ccdOfNode, cfg);
        if (outStats) *outStats = st;
    }
    return true;
}

void applySelectiveNba(const Graph& graph, Schedule& schedule, std::size_t threads,
                       const guide::Model* model, const MTaskPlanOptions& baseOptions) {
    if (schedule.partitionMode != PartitionMode::EventTwoLayer || schedule.simThreads <= 1 ||
        schedule.nodes.empty() || schedule.states.empty())
        return;
    auto options = resolveEnvOptions(baseOptions);
    if (options.selectiveNbaMode == SelectiveNbaMode::Off)
        return;
    const auto [numCcds, effCores] = effectiveTopology(schedule, options);
    options.coresPerCcd = effCores;
    const bool explicitMode =
        gSelectiveNbaModeOverride.load(std::memory_order_relaxed) >= 0 ||
        std::getenv("GRHSIM_SELECTIVE_NBA_MODE") != nullptr ||
        std::getenv("GRHSIM_SELECTIVE_NBA") != nullptr ||
        baseOptions.selectiveNbaMode != SelectiveNbaMode::CpWeighted;
    // Selective WAR-breaking NBA is strictly OFF on single-CCD (8T 1x8) and small unit tests (< 1024 nodes).
    if (!explicitMode && (numCcds < 2 || schedule.simThreads < 16 || schedule.nodes.size() < 1024))
        return;

    const auto numNodes = schedule.nodes.size();
    const auto numStates = schedule.states.size();
    const bool hasGuide = model && model->sampleCount() > 0;

    // 1. Identify dominant clock fire detector (so Selective NBA stays strictly posedge-only on real RTL!).
    std::unordered_map<uint32_t, std::size_t> fireCounts;
    std::size_t totalRegWrites = 0;
    for (std::size_t s = 0; s < numStates; ++s) {
        const auto& st = schedule.states[s];
        if (st.writers.empty() || graph.opKind(st.declaration) != dialect::grh::op::registerDecl)
            continue;
        for (auto w : st.writers) {
            if (w >= numNodes) continue;
            for (auto op : schedule.nodes[w].members) {
                const auto kind = graph.opKind(op);
                if (!isWrite(kind) || kind == dialect::grhsim::op::latchWritePort) continue;
                if (stateDeclaration(graph, op) != st.declaration) continue;
                const auto args = graph.opOperands(op);
                if (!args.empty()) {
                    ++fireCounts[args[0].index];
                    ++totalRegWrites;
                }
            }
        }
    }
    uint32_t dominantFireVal = UINT32_MAX;
    std::size_t dominantFireCount = 0;
    for (const auto& [valIdx, cnt] : fireCounts) {
        if (cnt > dominantFireCount || (cnt == dominantFireCount && valIdx < dominantFireVal)) {
            dominantFireCount = cnt;
            dominantFireVal = valIdx;
        }
    }
    const bool enforceDominantFire = totalRegWrites >= 64 && dominantFireCount * 2 >= totalRegWrites;

    // Collect eligible registerDecl states and their Compute write ops.
    std::unordered_map<OperationId, std::size_t, OperationIdHash> stateByDecl;
    stateByDecl.reserve(numStates);
    for (std::size_t s = 0; s < numStates; ++s)
        stateByDecl.emplace(schedule.states[s].declaration, s);

    std::vector<std::vector<OperationId>> stateWriteOps(numStates);
    std::vector<bool> eligible(numStates, false);
    std::vector<uint8_t> sparseFriendly(numStates, 0);
    for (std::size_t s = 0; s < numStates; ++s) {
        const auto& st = schedule.states[s];
        if (st.readers.empty() || st.writers.empty())
            continue;
        if (graph.opKind(st.declaration) != dialect::grh::op::registerDecl)
            continue;
        bool ok = true;
        for (auto w : st.writers) {
            if (w >= numNodes) { ok = false; break; }
            for (auto op : schedule.nodes[w].members) {
                const auto kind = graph.opKind(op);
                if (!isWrite(kind)) continue;
                if (stateDeclaration(graph, op) != st.declaration) continue;
                if (kind == dialect::grhsim::op::latchWritePort ||
                    !readAttribute<int64_t>(graph, op, "writerOrder").has_value()) {
                    ok = false;
                    break;
                }
                const auto args = graph.opOperands(op);
                if (enforceDominantFire && (args.empty() || args[0].index != dominantFireVal)) {
                    ok = false;
                    break;
                }
                stateWriteOps[s].push_back(op);
            }
            if (!ok) break;
        }
        if (ok && !stateWriteOps[s].empty()) {
            eligible[s] = true;
            uint32_t bw = 0;
            if (stateWriteOps[s].size() == 1 && detail::isSparseScalarStateDecl(graph, st.declaration, bw))
                sparseFriendly[s] = 1u;
        }
    }

    // 2. Build deduplicated fixed (E_data [non-const] + E_eff + ineligible RW/WW) vs removable RW-only edges.
    const auto edgeKey = [](NodeId u, NodeId v) -> uint64_t {
        return (static_cast<uint64_t>(u) << 32) | static_cast<uint64_t>(v);
    };
    std::unordered_set<uint64_t> fixedEdges;
    fixedEdges.reserve(schedule.boundaries.size() * 2 + 1024);
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode || row.producer >= numNodes) continue;
        for (auto v : row.consumers)
            if (v < numNodes && v != row.producer)
                fixedEdges.insert(edgeKey(row.producer, v));
    }
    {
        std::unordered_map<OperationId, NodeId, OperationIdHash> effects;
        for (auto u : schedule.compute)
            for (auto op : schedule.nodes[u].members)
                if (operationEffect(graph, op) == OpEffect::External)
                    effects.emplace(op, u);
        NodeId prev = noNode;
        for (auto op : orderedEffects(graph)) {
            const auto it = effects.find(op);
            if (it == effects.end() || relaxEffectOrder(graph, op, schedule.threadsDpi)) continue;
            if (prev != noNode && prev != it->second)
                fixedEdges.insert(edgeKey(prev, it->second));
            prev = it->second;
        }
    }
    std::unordered_map<uint64_t, std::vector<uint32_t>> rwCauses;
    std::vector<std::vector<std::pair<NodeId, NodeId>>> stateEdges(numStates);
    for (std::size_t s = 0; s < numStates; ++s) {
        const auto& st = schedule.states[s];
        const auto addStateEdge = [&](NodeId u, NodeId v) {
            if (u >= numNodes || v >= numNodes || u == v) return;
            const auto k = edgeKey(u, v);
            if (!eligible[s]) {
                fixedEdges.insert(k);
                return;
            }
            if (fixedEdges.contains(k)) return;
            auto& vec = rwCauses[k];
            if (vec.empty() || vec.back() != static_cast<uint32_t>(s)) {
                vec.push_back(static_cast<uint32_t>(s));
                stateEdges[s].emplace_back(u, v);
            }
        };
        for (auto r : st.readers)
            for (auto w : st.writers)
                addStateEdge(r, w);
        NodeId prev = noNode;
        for (auto w : st.writers) {
            if (prev != noNode) addStateEdge(prev, w);
            prev = w;
        }
    }
    // Remove any rwCauses entry that was later marked fixed by an ineligible state.
    std::erase_if(rwCauses, [&](const auto& entry) { return fixedEdges.contains(entry.first); });

    std::vector<Ids> succ(numNodes), pred(numNodes);
    for (auto k : fixedEdges) {
        const NodeId u = static_cast<NodeId>(k >> 32);
        const NodeId v = static_cast<NodeId>(k & 0xffffffffULL);
        succ[u].push_back(v);
        pred[v].push_back(u);
    }
    for (const auto& [k, _] : rwCauses) {
        const NodeId u = static_cast<NodeId>(k >> 32);
        const NodeId v = static_cast<NodeId>(k & 0xffffffffULL);
        succ[u].push_back(v);
        pred[v].push_back(u);
    }
    for (NodeId u = 0; u < numNodes; ++u) {
        std::ranges::sort(succ[u]);
        std::ranges::sort(pred[u]);
    }

    // Topological order of initial supernode DAG via Kahn.
    std::vector<uint32_t> indeg(numNodes, 0);
    for (NodeId v = 0; v < numNodes; ++v)
        indeg[v] = static_cast<uint32_t>(pred[v].size());
    Ids topo;
    topo.reserve(numNodes);
    for (NodeId u = 0; u < numNodes; ++u)
        if (indeg[u] == 0)
            topo.push_back(u);
    for (std::size_t i = 0; i < topo.size(); ++i) {
        const auto u = topo[i];
        for (auto v : succ[u])
            if (--indeg[v] == 0)
                topo.push_back(v);
    }
    if (topo.size() != numNodes)
        return; // Defensive: do not touch cyclic input.

    // Step 0 / W4.2: Weighted Critical-Path Selective NBA (CpWeighted) OR WarHub/HotXc.
    std::vector<bool> selected(numStates, false);
    std::size_t selectedCount = 0;

    const bool explicitCpWeighted =
        gSelectiveNbaModeOverride.load(std::memory_order_relaxed) == static_cast<int>(SelectiveNbaMode::CpWeighted) ||
        std::getenv("GRHSIM_SELECTIVE_NBA_MODE") != nullptr;
    if (options.selectiveNbaMode == SelectiveNbaMode::CpWeighted &&
        options.selectiveNbaBudget > 0 && (hasGuide || explicitCpWeighted)) {
        const std::size_t budget = options.selectiveNbaBudget;
        // Build stratified multi-scenario node duration matrix (R <= 32 scenarios for fast DP).
        const std::size_t rawK = (hasGuide && model->scenarioCount() > 0) ? model->scenarioCount() : 0;
        const std::size_t R = rawK > 0 ? std::min<std::size_t>(rawK, 32) : 1;
        std::vector<std::size_t> scenIdx(R, 0);
        if (rawK > 0) {
            for (std::size_t r = 0; r < R; ++r)
                scenIdx[r] = (r * rawK) / R;
        }
        std::vector<uint32_t> nodeW(R * numNodes, 0);
        std::vector<uint64_t> tmpScen(rawK);
        for (NodeId u = 0; u < numNodes; ++u) {
            if (schedule.nodes[u].snEvent && schedule.nodes[u].snEvent->kind == EventKind::Top)
                continue;
            const uint64_t statC = computeNodeCost(graph, schedule.nodes[u]);
            const uint64_t maxSane = std::max<uint64_t>(statC * 8, 65536);
            if (rawK > 0) {
                model->nodeScenarioWeights(statC, schedule.nodes[u].members, tmpScen);
                for (std::size_t r = 0; r < R; ++r) {
                    const uint64_t w = std::clamp<uint64_t>(tmpScen[scenIdx[r]], 1, maxSane);
                    nodeW[r * numNodes + u] = static_cast<uint32_t>(std::min<uint64_t>(w, UINT32_MAX / 4));
                }
            } else {
                const uint64_t w = hasGuide
                    ? std::clamp<uint64_t>(model->calibratedNodeWeight(statC, schedule.nodes[u].members), 1, maxSane)
                    : statC;
                nodeW[u] = static_cast<uint32_t>(std::min<uint64_t>(w, UINT32_MAX / 4));
            }
        }

        // Per-state commit cost proxy: staging/check overhead + gentle dynamic toggle-weighted
        // activation fanout cost (plus hard cap on extreme hot activateState bombs).
        std::vector<double> stateCommitCost(numStates, 10.0);
        std::vector<double> stateToggleP(numStates, 0.25);
        std::size_t hotFanoutCap = 48;
        if (const auto* capEnv = std::getenv("GRHSIM_SELECTIVE_NBA_FANOUT_CAP"); capEnv && capEnv[0] != '\0') {
            char* end = nullptr;
            const auto parsed = std::strtoull(capEnv, &end, 10);
            if (end && end != capEnv) hotFanoutCap = static_cast<std::size_t>(parsed);
        }
        for (std::size_t s = 0; s < numStates; ++s) {
            if (!eligible[s]) continue;
            const auto stType = dialect::grh::stateLogicalType(graph, schedule.states[s].declaration);
            uint64_t elems = 1;
            for (auto dim : stType.shape)
                elems = std::min<uint64_t>(1024, elems * std::max<uint64_t>(1, static_cast<uint64_t>(dim)));
            const uint64_t bytes = std::max<uint64_t>(1, (stType.leafWidth() + 7) / 8) * elems;
            const double pChg = hasGuide
                ? std::clamp(model->stateChangeProb(schedule.states[s].declaration), 0.005, 1.0)
                : 0.25;
            stateToggleP[s] = pChg;
            const double fanout = static_cast<double>(schedule.states[s].readers.size());
            const double clampedBytes = static_cast<double>(std::min<uint64_t>(bytes, 4096));
            stateCommitCost[s] = 1.0 + clampedBytes +
                                 4.0 * static_cast<double>(stateWriteOps[s].size()) +
                                 1.5 * pChg * fanout;
            if (hotFanoutCap > 0 && pChg > 0.05 && schedule.states[s].readers.size() > hotFanoutCap)
                stateCommitCost[s] = 1e12;
        }

        struct RwEdgeEntry {
            NodeId u;
            NodeId v;
            std::vector<uint32_t> causes;
            bool dead = false;
        };
        std::vector<RwEdgeEntry> rwList;
        rwList.reserve(rwCauses.size());
        for (const auto& [k, causes] : rwCauses) {
            rwList.push_back({static_cast<NodeId>(k >> 32), static_cast<NodeId>(k & 0xffffffffULL), causes, false});
        }
        std::ranges::sort(rwList, [](const RwEdgeEntry& a, const RwEdgeEntry& b) {
            return std::pair{a.u, a.v} < std::pair{b.u, b.v};
        });

        std::vector<uint64_t> topD(R * numNodes, 0), botD(R * numNodes, 0);
        std::vector<uint64_t> secPred(R * numNodes, 0), secSucc(R * numNodes, 0);
        std::vector<NodeId> bestPred(R * numNodes, noNode), bestSucc(R * numNodes, noNode);
        std::vector<uint64_t> span(R, 0);
        double initMeanSpan = 0.0, finalMeanSpan = 0.0;

        auto recomputeWeightedCps = [&]() {
            double sumSpan = 0.0;
            for (std::size_t r = 0; r < R; ++r) {
                const uint32_t* wR = nodeW.data() + r * numNodes;
                uint64_t* tR = topD.data() + r * numNodes;
                uint64_t* bR = botD.data() + r * numNodes;
                uint64_t* spR = secPred.data() + r * numNodes;
                uint64_t* ssR = secSucc.data() + r * numNodes;
                NodeId* bpR = bestPred.data() + r * numNodes;
                NodeId* bsR = bestSucc.data() + r * numNodes;
                uint64_t sMax = 0;
                for (auto u : topo) {
                    uint64_t m1 = 0, m2 = 0;
                    NodeId b1 = noNode;
                    for (auto p : pred[u]) {
                        const uint64_t cand = tR[p];
                        if (cand > m1) { m2 = m1; m1 = cand; b1 = p; }
                        else if (cand > m2) { m2 = cand; }
                    }
                    bpR[u] = b1;
                    spR[u] = m2;
                    tR[u] = m1 + wR[u];
                    sMax = std::max(sMax, tR[u]);
                }
                for (auto it = topo.rbegin(); it != topo.rend(); ++it) {
                    const auto u = *it;
                    uint64_t m1 = 0, m2 = 0;
                    NodeId b1 = noNode;
                    for (auto v : succ[u]) {
                        const uint64_t cand = bR[v];
                        if (cand > m1) { m2 = m1; m1 = cand; b1 = v; }
                        else if (cand > m2) { m2 = cand; }
                    }
                    bsR[u] = b1;
                    ssR[u] = m2;
                    bR[u] = m1 + wR[u];
                }
                span[r] = sMax;
                sumSpan += static_cast<double>(sMax);
            }
            return sumSpan / static_cast<double>(R);
        };

        auto cutStateEdges = [&](uint32_t s) {
            for (const auto& [eu, ev] : stateEdges[s]) {
                const auto it = rwCauses.find(edgeKey(eu, ev));
                if (it == rwCauses.end()) continue;
                bool allCut = true;
                for (auto cs : it->second)
                    if (!selected[cs]) { allCut = false; break; }
                if (!allCut) continue;
                auto& pvec = pred[ev];
                if (const auto pit = std::ranges::lower_bound(pvec, eu); pit != pvec.end() && *pit == eu)
                    pvec.erase(pit);
                auto& svec = succ[eu];
                if (const auto sit = std::ranges::lower_bound(svec, ev); sit != svec.end() && *sit == ev)
                    svec.erase(sit);
            }
        };

        initMeanSpan = recomputeWeightedCps();
        finalMeanSpan = initMeanSpan;
        double initMeanWarSpan = 0.0, finalMeanWarSpan = 0.0;

        auto computeWarSpans = [&](std::vector<uint64_t>& warSpan) {
            warSpan.assign(R, 0);
            for (auto& e : rwList) {
                if (e.dead) continue;
                std::size_t remCnt = 0;
                for (auto s : e.causes)
                    if (!selected[s]) ++remCnt;
                if (remCnt == 0) { e.dead = true; continue; }
                if (remCnt > 8) continue;
                for (std::size_t r = 0; r < R; ++r) {
                    const uint64_t tu = topD[r * numNodes + e.u];
                    const uint64_t bv = botD[r * numNodes + e.v];
                    // Ignore trivial leaf/root RW edges that cannot meaningfully shorten any path.
                    if (std::min(tu, bv) * 20 < span[r]) continue;
                    const uint64_t pl = tu + bv;
                    if (pl > warSpan[r]) warSpan[r] = pl;
                }
            }
            double sum = 0.0;
            for (auto ws : warSpan) sum += static_cast<double>(ws);
            return sum / static_cast<double>(R);
        };
        std::vector<uint64_t> warSpan(R, 0);
        initMeanWarSpan = computeWarSpans(warSpan);
        finalMeanWarSpan = initMeanWarSpan;

        constexpr std::size_t kBatchStates = 8;
        constexpr std::size_t kMaxRounds = 96;
        for (std::size_t round = 0; round < kMaxRounds && selectedCount < budget; ++round) {
            if (round > 0) {
                finalMeanSpan = recomputeWeightedCps();
                finalMeanWarSpan = computeWarSpans(warSpan);
            }
            // Aggregate multi-scenario cut relief by remaining cause-group relative to warSpan[r]
            // (ignoring trivial leaf/root RW edges where min(topD[u], botD[v]) < 5% of span).
            struct GroupScore {
                std::vector<uint32_t> states;
                double relief = 0.0;
                double score = 0.0;
            };
            std::unordered_map<std::size_t, std::size_t> groupIdx;
            std::vector<GroupScore> groups;
            auto hashVec = [](const std::vector<uint32_t>& v) -> std::size_t {
                std::size_t h = v.size();
                for (auto x : v) h ^= static_cast<std::size_t>(x) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                return h;
            };
            std::vector<uint32_t> rem;
            for (auto& e : rwList) {
                if (e.dead) continue;
                rem.clear();
                bool hasNonSparse = false;
                for (auto s : e.causes) {
                    if (selected[s]) continue;
                    if (options.warSparseOnly && !sparseFriendly[s]) { hasNonSparse = true; break; }
                    rem.push_back(s);
                }
                if (hasNonSparse) continue;
                if (rem.empty()) { e.dead = true; continue; }
                if (rem.size() > budget - selectedCount || rem.size() > 8) continue;

                double edgeRelief = 0.0;
                for (std::size_t r = 0; r < R; ++r) {
                    const uint64_t sp = warSpan[r];
                    if (sp == 0) continue;
                    const uint64_t tu = topD[r * numNodes + e.u];
                    const uint64_t bv = botD[r * numNodes + e.v];
                    const uint64_t gainBound = std::min(tu, bv);
                    if (gainBound * 20 < span[r]) continue;
                    const uint64_t pathLen = tu + bv;
                    if (pathLen * 100 < sp * 88) continue;
                    const uint64_t altV = (bestPred[r * numNodes + e.v] == e.u) ? secPred[r * numNodes + e.v] : tu;
                    const uint64_t altU = (bestSucc[r * numNodes + e.u] == e.v) ? secSucc[r * numNodes + e.u] : bv;
                    const uint64_t altPath = std::max(altV + bv, tu + altU);
                    const double rel = (pathLen > altPath) ? static_cast<double>(pathLen - altPath) : 0.0;
                    const double cpHit = (pathLen * 100 >= sp * 98) ? (0.08 * static_cast<double>(gainBound)) : 0.0;
                    edgeRelief += (rel + cpHit);
                }
                if (edgeRelief <= 0.0) continue;

                const std::size_t h = hashVec(rem);
                auto it = groupIdx.find(h);
                if (it != groupIdx.end() && groups[it->second].states == rem) {
                    groups[it->second].relief += edgeRelief;
                } else {
                    const std::size_t idx = groups.size();
                    groups.push_back({rem, edgeRelief, 0.0});
                    if (it == groupIdx.end()) groupIdx.emplace(h, idx);
                }
            }
            if (groups.empty()) break;
            for (auto& g : groups) {
                double denom = 1.0;
                for (auto s : g.states) denom += stateCommitCost[s];
                g.score = g.relief / denom;
            }
            std::ranges::sort(groups, [](const GroupScore& a, const GroupScore& b) {
                if (a.score != b.score) return a.score > b.score;
                return a.states < b.states;
            });

            std::size_t picked = 0;
            for (const auto& g : groups) {
                if (picked >= kBatchStates || selectedCount >= budget) break;
                std::size_t addCount = 0;
                for (auto s : g.states)
                    if (!selected[s]) ++addCount;
                if (addCount == 0 || selectedCount + addCount > budget) continue;
                for (auto s : g.states) {
                    if (selected[s]) continue;
                    selected[s] = true;
                    ++selectedCount;
                    ++picked;
                    cutStateEdges(s);
                }
            }
            if (picked == 0) break;
        }
        finalMeanSpan = recomputeWeightedCps();
        finalMeanWarSpan = computeWarSpans(warSpan);
        if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
            std::size_t totReaders = 0, hiFanout = 0;
            double hotReaders = 0.0;
            for (std::size_t s = 0; s < numStates; ++s) {
                if (!selected[s]) continue;
                const auto r = schedule.states[s].readers.size();
                totReaders += r;
                hotReaders += stateToggleP[s] * static_cast<double>(r);
                if (r > 16) ++hiFanout;
            }
            const double pct = initMeanSpan > 0.0 ? 100.0 * (initMeanSpan - finalMeanSpan) / initMeanSpan : 0.0;
            const double wpct = initMeanWarSpan > 0.0 ? 100.0 * (initMeanWarSpan - finalMeanWarSpan) / initMeanWarSpan : 0.0;
            std::fprintf(stderr,
                         "[mtask-dbg-nba] mode=cp-weighted R=%zu selected=%zu/%zu span=%.1f->%.1f (-%.2f%%) warSpan=%.1f->%.1f (-%.2f%%) readers=%zu hotReaders=%.1f hiFanout16=%zu\n",
                         R, selectedCount, budget, initMeanSpan, finalMeanSpan, pct,
                         initMeanWarSpan, finalMeanWarSpan, wpct, totReaders, hotReaders, hiFanout);
        }
    }

    if (options.selectiveNbaMode == SelectiveNbaMode::WarHub ||
        options.selectiveNbaMode == SelectiveNbaMode::HotXc) {
        std::vector<std::vector<uint32_t>> readerToStates(numNodes);
        for (std::size_t s = 0; s < numStates; ++s) {
            if (!eligible[s]) continue;
            for (auto r : schedule.states[s].readers)
                if (r < numNodes)
                    readerToStates[r].push_back(static_cast<uint32_t>(s));
        }
        std::vector<NodeId> warHubNodes;
        for (NodeId u = 0; u < numNodes; ++u) {
            if (schedule.nodes[u].kind != NodeKind::Call) continue;
            if (readerToStates[u].size() < 8) continue;
            bool hasSystemTask = false;
            for (auto op : schedule.nodes[u].members) {
                if (graph.opKind(op) == dialect::grhsim::op::systemTask) {
                    hasSystemTask = true;
                    break;
                }
            }
            if (!hasSystemTask) continue;
            warHubNodes.push_back(u);
        }
        // Break ALL widest systemTask WAR hubs first (e.g. compute_node_98510 & compute_node_98551).
        std::ranges::sort(warHubNodes, [&](NodeId a, NodeId b) {
            if (readerToStates[a].size() != readerToStates[b].size())
                return readerToStates[a].size() > readerToStates[b].size();
            return a < b;
        });
        const std::size_t maxWarHubStates = options.selectiveNbaWarCap;
        for (auto u : warHubNodes) {
            if (selectedCount >= maxWarHubStates) break;
            auto hubStates = readerToStates[u];
            std::ranges::sort(hubStates, [&](uint32_t a, uint32_t b) {
                const auto keyA = std::tuple{
                    stateWriteOps[a].size() > 4 ? 1 : 0,
                    -static_cast<int64_t>(schedule.states[a].writers.size()),
                    static_cast<int64_t>(stateWriteOps[a].size()),
                    a
                };
                const auto keyB = std::tuple{
                    stateWriteOps[b].size() > 4 ? 1 : 0,
                    -static_cast<int64_t>(schedule.states[b].writers.size()),
                    static_cast<int64_t>(stateWriteOps[b].size()),
                    b
                };
                return keyA < keyB;
            });
            for (auto s : hubStates) {
                if (selected[s]) continue;
                if (selectedCount >= maxWarHubStates) break;
                selected[s] = true;
                ++selectedCount;
                for (const auto& [eu, ev] : stateEdges[s]) {
                    const auto it = rwCauses.find(edgeKey(eu, ev));
                    if (it == rwCauses.end()) continue;
                    bool allCut = true;
                    for (auto cs : it->second)
                        if (!selected[cs]) { allCut = false; break; }
                    if (!allCut) continue;
                    auto& pvec = pred[ev];
                    if (const auto pit = std::ranges::lower_bound(pvec, eu); pit != pvec.end() && *pit == eu)
                        pvec.erase(pit);
                }
            }
        }
    }

    // Step A: Incremental longest-path RW depth-breaker (shatters spine to <= selectiveNbaDepthCap).
    const uint32_t targetL = static_cast<uint32_t>(options.selectiveNbaDepthCap);
    std::vector<uint32_t> dist(numNodes, 0);
    for (auto u : topo) {
        uint32_t d = 0;
        for (auto p : pred[u])
            d = std::max(d, dist[p] + 1);
        dist[u] = d;
    }
    std::priority_queue<std::pair<uint32_t, NodeId>> queue;
    for (NodeId u = 0; u < numNodes; ++u)
        if (dist[u] > targetL)
            queue.emplace(dist[u], u);

    std::vector<uint8_t> inTodo(numNodes, 0);
    // Map node -> topo index so incremental recomputation visits nodes in strict topo order.
    std::vector<uint32_t> topoPos(numNodes, 0);
    for (std::size_t i = 0; i < topo.size(); ++i) topoPos[topo[i]] = static_cast<uint32_t>(i);
    std::priority_queue<std::pair<uint32_t, NodeId>,
                        std::vector<std::pair<uint32_t, NodeId>>,
                        std::greater<>> todoTopo;

    const std::size_t maxDepthStates = options.selectiveNbaMode == SelectiveNbaMode::WarHub
        ? selectedCount + 200
        : (options.selectiveNbaMode == SelectiveNbaMode::CpWeighted
               ? options.selectiveNbaBudget
               : std::size_t{1024});
    while (!queue.empty() && selectedCount < maxDepthStates) {
        const auto [k, i] = queue.top();
        queue.pop();
        if (k != dist[i] || dist[i] <= targetL)
            continue;

        // Walk one longest path back from i and choose the cheapest RW cut closest to targetL,
        // strongly preferring sparse-eligible scalar states (P5C.1: zero legacy NBA!).
        NodeId cur = i;
        bool found = false;
        std::tuple<std::size_t, std::size_t, int64_t, NodeId, NodeId> bestKey{};
        NodeId bestU = noNode, bestV = noNode;
        while (dist[cur] > 0) {
            NodeId uBest = noNode;
            for (auto p : pred[cur]) {
                if (dist[p] + 1 == dist[cur]) {
                    uBest = p;
                    break; // pred[cur] is sorted ascending -> deterministic min predecessor!
                }
            }
            if (uBest == noNode) break;
            if (const auto it = rwCauses.find(edgeKey(uBest, cur)); it != rwCauses.end()) {
                std::size_t remC = 0, nonSparseC = 0;
                for (auto s : it->second) {
                    if (!selected[s]) {
                        ++remC;
                        if (options.warSparseOnly && !sparseFriendly[s]) ++nonSparseC;
                    }
                }
                if (remC > 0) {
                    const int64_t nearTarget = std::abs(static_cast<int64_t>(dist[cur]) -
                                                        static_cast<int64_t>(targetL));
                    const auto cand = std::tuple{nonSparseC, remC, nearTarget, cur, uBest};
                    if (!found || cand < bestKey) {
                        found = true;
                        bestKey = cand;
                        bestU = uBest;
                        bestV = cur;
                    }
                }
            }
            cur = uBest;
        }
        if (!found)
            break;

        // Select all causing states of (bestU -> bestV), remove newly dead RW edges, and update dist incrementally.
        const auto& causes = rwCauses.at(edgeKey(bestU, bestV));
        for (auto s : causes) {
            if (selected[s]) continue;
            selected[s] = true;
            ++selectedCount;
            for (const auto& [eu, ev] : stateEdges[s]) {
                const auto it = rwCauses.find(edgeKey(eu, ev));
                if (it == rwCauses.end()) continue;
                bool allCut = true;
                for (auto cs : it->second) {
                    if (!selected[cs]) { allCut = false; break; }
                }
                if (!allCut) continue;
                auto& pvec = pred[ev];
                if (const auto pit = std::ranges::lower_bound(pvec, eu); pit != pvec.end() && *pit == eu) {
                    pvec.erase(pit);
                    if (!inTodo[ev]) {
                        inTodo[ev] = 1;
                        todoTopo.emplace(topoPos[ev], ev);
                    }
                }
            }
        }
        while (!todoTopo.empty()) {
            const auto [_, v] = todoTopo.top();
            todoTopo.pop();
            inTodo[v] = 0;
            uint32_t nv = 0;
            for (auto p : pred[v])
                nv = std::max(nv, dist[p] + 1);
            if (nv == dist[v]) continue;
            dist[v] = nv;
            if (nv > targetL) queue.emplace(nv, v);
            for (auto t : succ[v]) {
                if (dist[t] > nv + 1 && !inTodo[t]) {
                    inTodo[t] = 1;
                    todoTopo.emplace(topoPos[t], t);
                }
            }
        }
        if (dist[i] > targetL)
            queue.emplace(dist[i], i);
    }

    // Step B (P3A-2): Composed Round-1 CCD-Only KM1 + Budgeted HotXc-WAR Cause-Group Sweep.
    // Composes with CpWeighted + depth44 (never mutually exclusive!) using full supernodes()
    // with Top pinning and scenCost, targeting cross-CCD WAR elimination under strict fanout caps.
    const bool multiCcd = options.hierarchical &&
                          schedule.simThreads >= 2 * options.coresPerCcd &&
                          schedule.simThreads % options.coresPerCcd == 0;
    // Phase-5 m5b (#325): On 2-CCD (16T), skip the 512-state HotXc-WAR sweep by default (unless
    // explicitly forced via GRHSIM_WAR_POST_XC=1) so 16T keeps lean CpWeighted+Depth44 sparse NBA
    // (~120 states, 0 legacy, minimal fixed-lane pinning) matching m1-16t's 23+ kHz efficiency!
    const bool explicitWarPostXc = std::getenv("GRHSIM_WAR_POST_XC") != nullptr;
    const bool allowWarPostXc = options.warPostXc && (explicitWarPostXc || numCcds >= 4);
    const bool runHotXc = multiCcd && numNodes >= schedule.simThreads &&
                          ((options.selectiveNbaMode == SelectiveNbaMode::HotXc && options.selectiveNbaMaxXc > 0) ||
                           (options.selectiveNbaMode == SelectiveNbaMode::CpWeighted && allowWarPostXc &&
                            options.warTotalBudget > 0));
    if (runHotXc) {
        std::size_t prePeeledStates = 0;
        std::size_t curHi16 = 0;
        for (std::size_t s = 0; s < numStates; ++s) {
            if (!schedule.states[s].nba.empty()) {
                ++prePeeledStates;
                if (schedule.states[s].readers.size() > 16) ++curHi16;
            } else if (selected[s] && schedule.states[s].readers.size() > 16) {
                ++curHi16;
            }
        }
        const std::size_t totalBudget = options.selectiveNbaMode == SelectiveNbaMode::HotXc
            ? (selectedCount + options.selectiveNbaMaxXc)
            : (options.warTotalBudget > prePeeledStates ? (options.warTotalBudget - prePeeledStates) : 0);
        if (selectedCount < totalBudget) {
            MTaskSchedule tmpPlan{.simThreads = schedule.simThreads};
            auto tmpDag = supernodes(graph, schedule, tmpPlan, model, /*includeAllFanoutIncoming=*/true);
            const auto tmpScen = buildScenarioBaseWeights(graph, schedule, model);
            if (tmpScen.K >= 2) {
                const std::size_t K = tmpScen.K;
                for (auto u : tmpDag.order) {
                    if (u >= tmpScen.numOrig) { tmpDag.nodes[u].scenCost = tmpDag.nodes[u].optCost; continue; }
                    const uint32_t* row = tmpScen.dur.data() + static_cast<std::size_t>(u) * K;
                    double meanV = 0.0;
                    for (std::size_t r = 0; r < K; ++r)
                        meanV += tmpScen.weights[r] * static_cast<double>(row[r]);
                    tmpDag.nodes[u].scenCost = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(meanV)));
                }
            } else {
                for (auto u : tmpDag.order) tmpDag.nodes[u].scenCost = tmpDag.nodes[u].optCost;
            }
            tmpDag.updateSpan();

            if (placeCcdOnlyKm1(graph, schedule, tmpDag, schedule.simThreads, model, options, &selected)) {
                std::vector<double> nodeWake(numNodes, 1.0);
                if (hasGuide) {
                    for (NodeId u = 0; u < numNodes; ++u)
                        nodeWake[u] = computeNodeWakeProb(schedule, u, model);
                }
                // Compute slack-weighted CP exposure on tmpDag for each node.
                uint64_t maxSpan = 1;
                for (auto u : tmpDag.order) {
                    const uint64_t wU = hasGuide ? tmpDag.nodes[u].scenCost : tmpDag.nodes[u].cost;
                    const uint64_t sp = (hasGuide ? tmpDag.nodes[u].scenDistTop : tmpDag.nodes[u].distTop) + wU +
                                        (hasGuide ? tmpDag.nodes[u].scenDistTail : tmpDag.nodes[u].distTail);
                    if (sp > maxSpan) maxSpan = sp;
                }
                auto edgeSlackWeight = [&](NodeId r, NodeId wNode) -> double {
                    const uint64_t topR = (hasGuide ? tmpDag.nodes[r].scenDistTop + tmpDag.nodes[r].scenCost
                                                    : tmpDag.nodes[r].distTop + tmpDag.nodes[r].cost);
                    const uint64_t botW = (hasGuide ? tmpDag.nodes[wNode].scenCost + tmpDag.nodes[wNode].scenDistTail
                                                    : tmpDag.nodes[wNode].cost + tmpDag.nodes[wNode].distTail);
                    const uint64_t pathLen = topR + botW;
                    const double slack = pathLen < maxSpan ? static_cast<double>(maxSpan - pathLen) : 0.0;
                    return std::exp(-slack / std::max(1.0, 0.08 * static_cast<double>(maxSpan)));
                };

                // Per-state sparse eligibility + commit cost.
                std::vector<double> stateCost(numStates, 1e12);
                std::vector<uint8_t> stateAllowed(numStates, 0);
                for (std::size_t s = 0; s < numStates; ++s) {
                    if (!eligible[s] || selected[s]) continue;
                    const auto& st = schedule.states[s];
                    const std::size_t fanout = st.readers.size();
                    if (fanout > options.warPostFanout) continue;
                    const auto stType = dialect::grh::stateLogicalType(graph, st.declaration);
                    uint64_t elems = 1;
                    for (auto dim : stType.shape)
                        elems = std::min<uint64_t>(1024, elems * std::max<uint64_t>(1, static_cast<uint64_t>(dim)));
                    const uint64_t bytes = std::max<uint64_t>(1, (stType.leafWidth() + 7) / 8) * elems;
                    const double pChg = hasGuide
                        ? std::clamp(model->stateChangeProb(st.declaration), 0.005, 1.0)
                        : 0.25;
                    const bool isSparse = sparseFriendly[s] != 0;
                    if (options.warSparseOnly && !isSparse) continue;
                    const double baseCost = 1.0 + static_cast<double>(std::min<uint64_t>(bytes, 256)) * 0.25 +
                                            3.0 * static_cast<double>(stateWriteOps[s].size()) +
                                            1.5 * pChg * static_cast<double>(fanout);
                    stateCost[s] = isSparse ? (0.5 * baseCost) : baseCost;
                    stateAllowed[s] = 1u;
                }

                // Aggregate cross-CCD WAR-only edges by exact remaining cause group.
                struct XcGroup {
                    std::vector<uint32_t> states;
                    double gain = 0.0;
                    std::size_t xcEdges = 0;
                    std::size_t hi16Need = 0;
                    double score = 0.0;
                };
                std::unordered_map<std::size_t, std::size_t> grpMap;
                std::vector<XcGroup> groups;
                auto hashVec = [](const std::vector<uint32_t>& v) -> std::size_t {
                    std::size_t h = v.size();
                    for (auto x : v) h ^= static_cast<std::size_t>(x) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                    return h;
                };
                std::size_t initXcWarEdges = 0;
                std::vector<uint32_t> rem;
                for (const auto& [k, causes] : rwCauses) {
                    const NodeId u = static_cast<NodeId>(k >> 32);
                    const NodeId v = static_cast<NodeId>(k & 0xffffffffULL);
                    if (u >= numNodes || v >= numNodes || tmpDag.nodes[u].ccd == tmpDag.nodes[v].ccd)
                        continue;
                    rem.clear();
                    bool okGrp = true;
                    for (auto s : causes) {
                        if (selected[s]) continue;
                        if (!stateAllowed[s]) { okGrp = false; break; }
                        rem.push_back(s);
                    }
                    if (rem.empty()) continue;
                    ++initXcWarEdges;
                    if (!okGrp || rem.size() > 4) continue;
                    const double gEdge = 1.0 + 3.0 * edgeSlackWeight(u, v) + nodeWake[u] + nodeWake[v];
                    const std::size_t h = hashVec(rem);
                    auto it = grpMap.find(h);
                    if (it != grpMap.end() && groups[it->second].states == rem) {
                        groups[it->second].gain += gEdge;
                        ++groups[it->second].xcEdges;
                    } else {
                        std::size_t h16 = 0;
                        for (auto s : rem)
                            if (schedule.states[s].readers.size() > 16) ++h16;
                        const std::size_t idx = groups.size();
                        groups.push_back({rem, gEdge, 1, h16, 0.0});
                        if (it == grpMap.end()) grpMap.emplace(h, idx);
                    }
                }
                for (auto& g : groups) {
                    double denom = 1.0;
                    for (auto s : g.states) denom += stateCost[s];
                    g.score = g.gain / denom;
                }
                std::ranges::sort(groups, [](const XcGroup& a, const XcGroup& b) {
                    if (a.score != b.score) return a.score > b.score;
                    return a.states < b.states;
                });

                const std::size_t beforePostXc = selectedCount;
                for (const auto& g : groups) {
                    if (selectedCount >= totalBudget) break;
                    if (g.xcEdges == 0 || g.gain < 1.05) continue;
                    std::size_t addS = 0, addHi16 = 0;
                    for (auto s : g.states) {
                        if (selected[s]) continue;
                        ++addS;
                        const double pChg = hasGuide
                            ? std::clamp(model->stateChangeProb(schedule.states[s].declaration), 0.005, 1.0)
                            : 0.25;
                        if (schedule.states[s].readers.size() > 16 && pChg > 0.10) ++addHi16;
                    }
                    if (addS == 0 || selectedCount + addS > totalBudget) continue;
                    if (curHi16 + addHi16 > options.warHi16Max) continue;
                    for (auto s : g.states) {
                        if (selected[s]) continue;
                        selected[s] = true;
                        ++selectedCount;
                        const double pChg = hasGuide
                            ? std::clamp(model->stateChangeProb(schedule.states[s].declaration), 0.005, 1.0)
                            : 0.25;
                        if (schedule.states[s].readers.size() > 16 && pChg > 0.10) ++curHi16;
                    }
                }
                if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
                    std::size_t postXcWarEdges = 0;
                    for (const auto& [k, causes] : rwCauses) {
                        const NodeId u = static_cast<NodeId>(k >> 32);
                        const NodeId v = static_cast<NodeId>(k & 0xffffffffULL);
                        if (u >= numNodes || v >= numNodes || tmpDag.nodes[u].ccd == tmpDag.nodes[v].ccd)
                            continue;
                        bool alive = false;
                        for (auto s : causes) if (!selected[s]) { alive = true; break; }
                        if (alive) ++postXcWarEdges;
                    }
                    const double pct = initXcWarEdges > 0
                        ? 100.0 * (static_cast<double>(initXcWarEdges) - static_cast<double>(postXcWarEdges)) /
                              static_cast<double>(initXcWarEdges)
                        : 0.0;
                    std::fprintf(stderr,
                                 "[mtask-dbg-nba-postxc] initXcWar=%zu postXcWar=%zu (-%.1f%%) added=%zu totalNba=%zu (pre=%zu cp+depth=%zu post=%zu) hi16=%zu/%zu\n",
                                 initXcWarEdges, postXcWarEdges, pct, selectedCount - beforePostXc,
                                 prePeeledStates + selectedCount, prePeeledStates, beforePostXc,
                                 selectedCount - beforePostXc, curHi16, options.warHi16Max);
                }
            }
        }
    }

    if (selectedCount == 0)
        return;

    // Step C: Apply selected states to schedule preserving all verify-events & verify-plan invariants.
    const auto operations = graph.operations();
    const auto maxOpIndex = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<bool> peeledOp(static_cast<std::size_t>(maxOpIndex) + 1, false);

    std::size_t totalNbaWriters = 0;
    for (std::size_t s = 0; s < numStates; ++s) {
        auto& st = schedule.states[s];
        if (selected[s]) {
            for (auto op : stateWriteOps[s]) {
                peeledOp[op.index] = true;
                st.nba.push_back(op);
            }
            std::ranges::sort(st.nba, {}, [&](OperationId op) {
                return std::pair{readAttribute<int64_t>(graph, op, "writerOrder").value_or(-1), op.index};
            });
            st.nba.erase(std::unique(st.nba.begin(), st.nba.end()), st.nba.end());
            st.writers.clear();
        }
        totalNbaWriters += st.nba.size();
    }
    schedule.partitionMetrics.peeledWriters = totalNbaWriters;

    const bool hasSemantic = schedule.semanticOwners.size() == schedule.units.size() && !schedule.units.empty();
    std::vector<uint32_t> unitPos(hasSemantic ? static_cast<std::size_t>(maxOpIndex) + 1 : 0, UINT32_MAX);
    if (hasSemantic) {
        for (uint32_t i = 0; i < schedule.units.size(); ++i)
            unitPos[schedule.units[i].index] = i;
        for (std::size_t s = 0; s < numStates; ++s) {
            if (!selected[s]) continue;
            for (auto op : stateWriteOps[s]) {
                const auto pos = unitPos[op.index];
                if (pos != UINT32_MAX)
                    schedule.semanticOwners[pos] = pos;
            }
        }
    }

    // Remove peeled ops from Compute boxes and repair semanticOwners / box metadata.
    const auto capLimit = schedule.capacityLimit();
    for (auto& box : schedule.nodes) {
        std::erase_if(box.members, [&](OperationId op) { return peeledOp[op.index]; });
        if (box.members.empty())
            continue;
        if (hasSemantic) {
            uint32_t survivingRoot = UINT32_MAX;
            for (auto op : box.members) {
                const auto pos = unitPos[op.index];
                if (pos != UINT32_MAX && schedule.semanticOwners[pos] == pos) {
                    survivingRoot = pos;
                    break;
                }
            }
            for (auto op : box.members) {
                const auto pos = unitPos[op.index];
                if (pos == UINT32_MAX) continue;
                const auto root = schedule.semanticOwners[pos];
                if (root < schedule.units.size() && peeledOp[schedule.units[root].index]) {
                    if (survivingRoot == UINT32_MAX) {
                        survivingRoot = pos;
                        schedule.semanticOwners[pos] = pos;
                    } else {
                        schedule.semanticOwners[pos] = survivingRoot;
                    }
                }
            }
            std::size_t roots = 0;
            for (auto op : box.members) {
                const auto pos = unitPos[op.index];
                if (pos != UINT32_MAX && schedule.semanticOwners[pos] == pos)
                    ++roots;
            }
            box.oversizedSemanticRoots = roots > capLimit ? roots : 0;
        }
        setEventNodeLegacyFields(graph, box);
    }

    // Compact away any emptied Compute boxes.
    if (std::ranges::any_of(schedule.nodes, [](const Node& n) { return n.members.empty(); })) {
        std::vector<NodeId> remap(numNodes, noNode);
        std::vector<Node> compactNodes;
        compactNodes.reserve(numNodes);
        for (NodeId u = 0; u < numNodes; ++u) {
            if (schedule.nodes[u].members.empty()) continue;
            remap[u] = compactNodes.size();
            compactNodes.push_back(std::move(schedule.nodes[u]));
        }
        schedule.nodes = std::move(compactNodes);
        Ids newCompute;
        newCompute.reserve(schedule.nodes.size());
        for (auto u : schedule.compute)
            if (remap[u] != noNode) newCompute.push_back(remap[u]);
        schedule.compute = std::move(newCompute);
        const auto remapList = [&](Ids& list) {
            Ids out;
            out.reserve(list.size());
            for (auto u : list)
                if (remap[u] != noNode) out.push_back(remap[u]);
            std::ranges::sort(out);
            out.erase(std::unique(out.begin(), out.end()), out.end());
            list = std::move(out);
        };
        for (auto& st : schedule.states) {
            remapList(st.readers);
            remapList(st.writers);
        }
        for (auto& copy : schedule.copies)
            if (copy.destination < remap.size() && remap[copy.destination] != noNode)
                copy.destination = remap[copy.destination];
    }

    recomputeSnEventsAfterNba(graph, schedule);
    buildBoundaries(graph, schedule, threads);
}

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
    const auto* cut = schedule.stateCut ? &*schedule.stateCut : nullptr;
    const bool hierCut = cut && cut->hierarchical;
    visitEdges(graph, schedule, [&](NodeId u) { return owner.at(u) != noNode; },
               [&](NodeId u, NodeId v, std::size_t, bool war) {
                   if (hierCut && cut->islandOfNode[u] != cut->islandOfNode[v]) return;
                   if (war && inactiveReader == u) return;
                   const auto a = owner[u], b = owner[v];
                   if (a != b) pred[b].push_back(a);
               });
    v050_single::reducePredecessors(pred);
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
    planMTasks(graph, schedule, nullptr, {});
}

void planMTasks(const Graph& graph, Schedule& schedule, const guide::Model* model,
                const MTaskPlanOptions& baseOptions) {
    if (!schedule.cacheGroups || schedule.simThreads % schedule.cacheGroups)
        throw std::invalid_argument("Cache groups must divide simulation threads");
    if (schedule.simThreads == 1)
        return;
    const auto threads = schedule.simThreads;
    if (!threads || threads > 256 || schedule.partitionMode != PartitionMode::EventTwoLayer)
        throw std::invalid_argument("MTasks require event-two-layer and 2..256 simulation threads");
    if (schedule.compute.size() != schedule.nodes.size())
        throw std::invalid_argument("Incomplete Compute order in MTask input");

    auto options = resolveEnvOptions(baseOptions);
    const auto [numCcds, effCores] = effectiveTopology(schedule, options);
    // GOLDEN RULE: Single-CCD (1x8 8T) and unguided 2-group dual-cluster upstream tests run v050_single's
    // exact upstream dev-opt2 path (preserving 8T 1x8 + dual-cluster short-row packing & zero regression!).
    if (numCcds < 2 || !options.hierarchical ||
        (!model && schedule.cacheGroups == 2 && !schedule.stateCut)) {
        v050_single::planMTasksSingleCcd(graph, schedule);
        return;
    }
    options.coresPerCcd = effCores;
    PlacementMode placementMode = hasMtKaHyPar() ? PlacementMode::HierarchicalKm1 : PlacementMode::LegacyFallback;
    const bool wantKm1 = placementMode == PlacementMode::HierarchicalKm1;

    MTaskSchedule plan{.simThreads = threads};
    auto dag = supernodes(graph, schedule, plan, model, wantKm1);
    const auto& nodes = dag.nodes;
    const auto n = nodes.size();

    // W5.0 P0.14 + P3 Forensics Fix (#265): Capture matched-weight SpanAudit and populate
    // pure linear expected mean `scenCost` on every supernode (zero per-node p95 bias;
    // p95/CVaR95 stays strictly at aggregate makespan J_64 where quantiles are mathematically valid!).
    auto scenAudit = buildScenarioBaseWeights(graph, schedule, model);
    if (scenAudit.K >= 2) {
        const std::size_t K = scenAudit.K;
        for (auto u : dag.order) {
            if (u >= scenAudit.numOrig) {
                dag.nodes[u].scenCost = dag.nodes[u].optCost;
                continue;
            }
            const uint32_t* row = scenAudit.dur.data() + static_cast<std::size_t>(u) * K;
            double meanV = 0.0;
            for (std::size_t r = 0; r < K; ++r)
                meanV += scenAudit.weights[r] * static_cast<double>(row[r]);
            uint64_t scVal = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(meanV)));
            if (dag.nodes[u].coldSystemTask)
                scVal = std::min(scVal, dag.nodes[u].optCost);
            dag.nodes[u].scenCost = scVal;
        }
    } else {
        for (auto u : dag.order)
            dag.nodes[u].scenCost = dag.nodes[u].optCost;
    }
    dag.updateSpan();

    std::vector<SpanAuditStage> spanAudit;
    spanAudit.push_back(captureSpanAudit("pre_coarsen", dag, scenAudit));

    const bool hasGuide = model && model->sampleCount() > 0;
    const bool largeSingleCcd = placementMode == PlacementMode::SingleCcdKm1 && dag.order.size() >= 16384;
    const std::size_t coarsenThreshold = options.targetTasks > 0
        ? options.targetTasks
        : (placementMode == PlacementMode::HierarchicalKm1
               ? (dag.order.size() >= 4096
                      ? std::clamp<std::size_t>(96 * threads, 64, 2048)
                      : std::clamp<std::size_t>(32 * threads, 64, 2048))
               : (largeSingleCcd ? std::clamp<std::size_t>(128 * threads, 256, 1024) : 32 * threads));
    // Phase-4 P4.2: Capture original topological rank from schedule.compute so member ordering
    // through blocker splits stays strictly topological (replacing blind NodeId sort!).
    std::vector<uint32_t> origComputeRank(n, UINT32_MAX);
    for (uint32_t i = 0; i < schedule.compute.size(); ++i)
        if (schedule.compute[i] < n)
            origComputeRank[schedule.compute[i]] = i;

    std::vector<uint64_t> origCosts, origOptCosts, origScenCosts;
    if (dag.order.size() > coarsenThreshold) {
        origCosts.reserve(n);
        origOptCosts.reserve(n);
        origScenCosts.reserve(n);
        for (const auto& node : nodes) {
            origCosts.push_back(node.cost);
            origOptCosts.push_back(node.optCost);
            origScenCosts.push_back(node.scenCost);
        }
        coarsen(graph, dag, schedule, plan.totalCost, model, options, placementMode, spanAudit, scenAudit);
        for (auto u : dag.order) {
            std::ranges::sort(dag.nodes[u].members, {}, [&](NodeId m) {
                return m < origComputeRank.size() ? origComputeRank[m] : static_cast<uint32_t>(m);
            });
        }
        splitWideTasksHierarchical(graph, schedule, dag, origCosts, origOptCosts, origScenCosts, plan.totalCost);
        if (placementMode == PlacementMode::HierarchicalKm1 && hasGuide)
            splitCriticalBlockerTasks(graph, schedule, dag, origCosts, origOptCosts, origScenCosts, threads, options, hasGuide);
    } else if (placementMode == PlacementMode::HierarchicalKm1 && dag.order.size() >= threads) {
        if (!placeHierarchicalKm1(graph, schedule, dag, threads, model, options, nullptr, &scenAudit))
            placementMode = PlacementMode::LegacyFallback;
    }
    spanAudit.push_back(captureSpanAudit("post_coarsen", dag, scenAudit));

    const bool usedHierarchical = placementMode == PlacementMode::HierarchicalKm1;
    const bool useScenarioSchedule =
        options.scenarioSchedule &&
        (placementMode == PlacementMode::HierarchicalKm1 || placementMode == PlacementMode::SingleCcdKm1);

    const std::size_t numTasks = dag.order.size();
    const auto priors = cost::HwCostPriors::forTopology(
        static_cast<uint32_t>(threads), static_cast<uint32_t>(options.coresPerCcd));

    // W5.1: Deduplicated per-segment-edge cache-line counts for physical edgeLatencyTicks.
    std::vector<uint32_t> ownerOfOrig(n, UINT32_MAX);
    for (auto u : dag.order)
        for (auto m : nodes[u].members)
            if (m < ownerOfOrig.size()) ownerOfOrig[m] = u;
    std::unordered_map<uint64_t, uint32_t> segEdgeLines;
    if (hasGuide)
        segEdgeLines = buildEdgeCacheLines(graph, schedule, ownerOfOrig);

    if (usedHierarchical) {
        refineTaskCcdCut4D(dag, threads, options, hasGuide, segEdgeLines, &scenAudit);
        colocateCriticalSpine(dag, threads, options, hasGuide, priors, segEdgeLines, &scenAudit);
    }
    if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
        const auto& baseAudit = spanAudit.front();
        for (const auto& st : spanAudit) {
            const double iStat = baseAudit.staticSpan > 0
                ? static_cast<double>(st.staticSpan) / static_cast<double>(baseAudit.staticSpan) : 1.0;
            const double iCal = baseAudit.calibratedSpan > 0
                ? static_cast<double>(st.calibratedSpan) / static_cast<double>(baseAudit.calibratedSpan) : 1.0;
            const double iScen = baseAudit.scenarioMeanSpan > 0.0
                ? st.scenarioMeanSpan / baseAudit.scenarioMeanSpan : 1.0;
            std::fprintf(stderr,
                         "[mtask-dbg-span-audit] stage=%-20s nodes=%6zu edges=%7zu depth=%2zu statCP=%7llu(%.2fx) calCP=%7llu(%.2fx) scenCP=%.1f(p95=%.1f,%.2fx)\n",
                         st.name.c_str(), st.nodes, st.edges, st.depth,
                         static_cast<unsigned long long>(st.staticSpan), iStat,
                         static_cast<unsigned long long>(st.calibratedSpan), iCal,
                         st.scenarioMeanSpan, st.scenarioP95Span, iScen);
        }
        std::size_t cTop = 0, cSparse = 0, cFast = 0, nTop = 0, nSparse = 0, nFast = 0;
        std::size_t maxLvl = 0;
        uint64_t costTop = 0;
        for (auto u : dag.order) {
            maxLvl = std::max(maxLvl, nodes[u].level);
            if (nodes[u].eventClass == EventClass::Top) { ++cTop; nTop += nodes[u].members.size(); costTop += nodes[u].cost; }
            else if (nodes[u].eventClass == EventClass::Sparse) { ++cSparse; nSparse += nodes[u].members.size(); }
            else { ++cFast; nFast += nodes[u].members.size(); }
        }
        std::fprintf(stderr,
                     "[mtask-dbg] mode=%s tasks=%zu top=%zu(nodes=%zu,cost=%llu) sparse=%zu(nodes=%zu) fast=%zu(nodes=%zu) maxLevel=%zu hier=%d\n",
                     std::string(placementModeName(placementMode)).c_str(),
                     dag.order.size(), cTop, nTop, static_cast<unsigned long long>(costTop),
                     cSparse, nSparse, cFast, nFast, maxLvl, usedHierarchical ? 1 : 0);
    }
    const auto execCostOf = [&](NodeId u) -> uint64_t {
        if (hasGuide)
            return std::max<uint64_t>(1, nodes[u].scenCost > 0 ? nodes[u].scenCost : nodes[u].optCost);
        return std::max<uint64_t>(1, nodes[u].cost);
    };
    uint64_t totalExecCost = 0;
    for (auto u : dag.order)
        totalExecCost += execCostOf(u);
    const uint64_t meanExecCost = std::max<uint64_t>(1, totalExecCost / std::max<std::size_t>(1, numTasks));

    // Replace task-count-dependent commIntra=meanExecCost/4 with physical HwCostPriors when hasGuide.
    const auto commIntra = hasGuide
        ? static_cast<uint64_t>(std::llround(priors.edgeLatencyTicks(cost::DistanceClass::IntraCcd, 1, true)))
        : std::max<uint64_t>(1, plan.totalCost / std::max<std::size_t>(1, numTasks) / 8);
    const auto commInter = hasGuide
        ? (usedHierarchical
               ? static_cast<uint64_t>(std::llround(priors.edgeLatencyTicks(cost::DistanceClass::CrossCcd, 1, true)))
               : commIntra)
        : (usedHierarchical ? commIntra * options.interCcdLatencyRatio : commIntra);
    const auto coresPerCcd = options.coresPerCcd;
    const auto ccdOf = [&](uint32_t t) -> std::size_t {
        return usedHierarchical ? (t / coresPerCcd) : 0;
    };
    const auto edgeLinesOf = [&](NodeId u, NodeId v) -> uint32_t {
        if (!hasGuide) return 1u;
        const auto it = segEdgeLines.find((static_cast<uint64_t>(u) << 32) | v);
        return it != segEdgeLines.end() ? it->second : 0u;
    };
    const auto edgeLatency = [&](NodeId u, uint32_t tu, NodeId v, uint32_t tv) -> uint64_t {
        if (tu == tv) return 0;
        if (!hasGuide)
            return ccdOf(tu) == ccdOf(tv) ? commIntra : commInter;
        const auto dist = (ccdOf(tu) == ccdOf(tv)) ? cost::DistanceClass::IntraCcd
                                                   : cost::DistanceClass::CrossCcd;
        return static_cast<uint64_t>(std::llround(
            priors.edgeLatencyTicks(dist, edgeLinesOf(u, v), /*needsSync=*/true)));
    };
    const auto ccdEdgeLatency = [&](NodeId u, NodeId v) -> uint64_t {
        const bool diffCcd = usedHierarchical && (nodes[u].ccd != nodes[v].ccd);
        const bool diffPart = nodes[u].part != nodes[v].part;
        if (!diffCcd && !diffPart) return 0;
        if (!hasGuide) return diffCcd ? commInter : commIntra;
        const auto dist = diffCcd ? cost::DistanceClass::CrossCcd : cost::DistanceClass::IntraCcd;
        return static_cast<uint64_t>(std::llround(
            priors.edgeLatencyTicks(dist, edgeLinesOf(u, v), /*needsSync=*/true)));
    };

    std::vector<uint64_t> bottom(n), optBottom(n), commTop(n), commBottom(n), finish(n), available(threads), work(threads);
    std::vector<int64_t> schedPrio(n);
    Ids remaining(n), assigned(n);
    std::priority_queue<std::pair<int64_t, NodeId>> ready;
    for (auto u : dag.order) {
        uint64_t maxPredArr = 0;
        for (auto p : nodes[u].pred) {
            const uint64_t eComm = ccdEdgeLatency(p, u);
            maxPredArr = std::max(maxPredArr, commTop[p] + execCostOf(p) + eComm);
        }
        commTop[u] = maxPredArr;
    }
    for (auto it = dag.order.rbegin(); it != dag.order.rend(); ++it) {
        const auto u = *it;
        uint64_t maxCommSucc = 0;
        std::size_t remoteCcdSuccs = 0;
        std::size_t remoteCoreSuccs = 0;
        for (auto v : nodes[u].succ) {
            bottom[u] = std::max(bottom[u], bottom[v]);
            optBottom[u] = std::max(optBottom[u], optBottom[v]);
            const uint64_t eComm = ccdEdgeLatency(u, v);
            if (usedHierarchical && nodes[u].ccd != nodes[v].ccd) ++remoteCcdSuccs;
            else if (nodes[u].part != nodes[v].part) ++remoteCoreSuccs;
            maxCommSucc = std::max(maxCommSucc, commBottom[v] + eComm);
        }
        bottom[u] += nodes[u].cost;
        optBottom[u] += nodes[u].optCost;
        // Phase-6 P6C.2: Add +370t per outgoing cross-CCD edge (capped at 16) into commBottom &
        // schedPrio so tiny high-fanout cross-CCD blockers (e.g. Task 2097 33 t/c blocking 102.7k t/c)
        // dispatch immediately at Step=1..5 instead of Step=43!
        const uint64_t xccdFanoutBonus = usedHierarchical
            ? (uint64_t{370} * std::min<uint64_t>(remoteCcdSuccs, 16))
            : uint64_t{0};
        commBottom[u] = execCostOf(u) + maxCommSucc + xccdFanoutBonus;
        const bool coldSink = nodes[u].succ.empty() && nodes[u].coldSystemTask;
        if (coldSink) {
            schedPrio[u] = std::numeric_limits<int64_t>::min() / 2;
        } else {
            int64_t prio = static_cast<int64_t>(commBottom[u]) - static_cast<int64_t>(commTop[u]);
            // Phase-6 m6b: On C >= 4, prioritize active zero-pred root tasks (pred.empty() && !succ.empty())
            // so heavy Step-1 roots (e.g. T30/26/22/19) launch immediately at Step=1 (16T/8T untouched!).
            if (usedHierarchical && options.coresPerCcd > 0 && threads / options.coresPerCcd >= 4 &&
                nodes[u].pred.empty() && !nodes[u].succ.empty()) {
                prio += 4000;
            }
            if (remoteCcdSuccs > 0) {
                prio += static_cast<int64_t>(commInter) + static_cast<int64_t>(xccdFanoutBonus);
                if (execCostOf(u) <= meanExecCost) prio += static_cast<int64_t>(commInter);
                if (execCostOf(u) <= 300) prio += 1500;
            } else if (remoteCoreSuccs > 0) {
                prio += static_cast<int64_t>(commIntra);
            }
            schedPrio[u] = prio;
        }
        plan.criticalPathCost = std::max(plan.criticalPathCost, bottom[u]);
        plan.dagEdges += nodes[u].pred.size();
        remaining[u] = nodes[u].pred.size();
        if (!remaining[u])
            ready.emplace(schedPrio[u], u);
    }

    // Exact bitset transitive wait reduction for M <= 16384; vector-clock fallback above.
    const bool useBitsetWaits = numTasks <= 16384;
    const std::size_t bitWords = useBitsetWaits ? (numTasks + 63) / 64 : 0;
    std::vector<uint64_t> strictAnc(useBitsetWaits ? numTasks * bitWords : 0, 0);
    std::vector<uint64_t> baseAnc(bitWords, 0);
    std::vector<uint32_t> lastTask(threads, UINT32_MAX);
    std::vector<uint32_t> threadStep(threads, 0);

    using Progress = std::vector<uint32_t>;
    std::vector<Progress> known(useBitsetWaits ? 0 : threads, Progress(useBitsetWaits ? 0 : threads)), published;

    plan.tasks.reserve(numTasks);
    Ids groups, wave(n), last(threads);
    groups.reserve(numTasks);
    Ids owner(n);
    for (auto u : dag.order)
        for (auto member : nodes[u].members)
            owner[member] = u;
    std::vector<uint64_t> local(threads);
    std::vector<uint64_t> ccdLocal(usedHierarchical ? (threads / coresPerCcd) : 1);

    uint64_t simWaitPass1 = 0;
    while (!ready.empty()) {
        const auto u = ready.top().second;
        ready.pop();
        const auto& group = nodes[u];
        const auto uExec = execCostOf(u);
        auto& task = plan.tasks.emplace_back();
        task.id = static_cast<uint32_t>(plan.tasks.size() - 1);
        assigned[u] = task.id;
        task.cost = group.cost;
        task.homeCcd = usedHierarchical ? static_cast<uint32_t>(group.ccd) : 0u;
        task.bLevel = commBottom[u];

        // Charge transfers even when arrival is hidden by earlier work.
        std::ranges::fill(local, 0);
        std::ranges::fill(ccdLocal, 0);
        uint64_t weight = 0;
        for (auto member : group.members) {
            for (auto source : dag.incoming[member]) {
                const auto pred = owner[source];
                if (pred == u) continue;
                const auto pt = plan.tasks[assigned[pred]].thread;
                ++local[pt];
                if (usedHierarchical)
                    ++ccdLocal[pt / coresPerCcd];
                ++weight;
            }
        }

        Ids predecessors;
        predecessors.reserve(group.pred.size());
        for (auto p : group.pred)
            predecessors.push_back(assigned[p]);
        std::ranges::sort(predecessors, std::greater{});

        if (useBitsetWaits) {
            std::ranges::fill(baseAnc, 0);
            for (auto pid : predecessors) {
                const auto* src = strictAnc.data() + static_cast<std::size_t>(pid) * bitWords;
                for (std::size_t w = 0; w < bitWords; ++w)
                    baseAnc[w] |= src[w];
            }
        }

        const uint32_t tBegin = usedHierarchical ? static_cast<uint32_t>(group.ccd * coresPerCcd) : 0u;
        const uint32_t tEnd = usedHierarchical
            ? static_cast<uint32_t>(std::min<std::size_t>(threads, (group.ccd + 1) * coresPerCcd))
            : static_cast<uint32_t>(threads);

        Progress selected, progress;
        std::vector<MTaskWait> waits;
        uint64_t best = UINT64_MAX;
        uint64_t bestStart = 0;
        for (uint32_t t = tBegin; t < tEnd; ++t) {
            auto start = available[t];
            for (auto p : group.pred)
                start = std::max(start, finish[p] + edgeLatency(p, plan.tasks[assigned[p]].thread, u, t));

            // W5.1: Zero double-counting when hasGuide (edgeLatencyTicks already prices cache-line transfer!).
            uint64_t refill = 0;
            if (!hasGuide) {
                if (usedHierarchical) {
                    const auto myCcd = t / coresPerCcd;
                    const auto sameCcdOther = ccdLocal[myCcd] - local[t];
                    const auto remoteCcd = weight - ccdLocal[myCcd];
                    refill = std::min(
                        sameCcdOther * 4 + remoteCcd * (4 * options.interCcdLatencyRatio),
                        uExec / 2);
                } else {
                    refill = std::min((weight - local[t]) * std::min<std::size_t>(8, threads), uExec / 2);
                }
            }
            const auto home = (n <= 32 * threads && !usedHierarchical) ||
                              (usedHierarchical && group.eventClass == EventClass::Top) ||
                              group.part == t
                ? uint64_t{0}
                : std::min(uExec, commIntra);

            waits.clear();
            uint64_t waitPenalty = 0;
            if (useBitsetWaits) {
                const auto prev = lastTask[t];
                const uint64_t* prevAnc = prev != UINT32_MAX
                    ? strictAnc.data() + static_cast<std::size_t>(prev) * bitWords
                    : nullptr;
                for (auto id : predecessors) {
                    const auto wIdx = id / 64;
                    const auto wBit = uint64_t{1} << (id % 64);
                    if (baseAnc[wIdx] & wBit)
                        continue;
                    if (prev != UINT32_MAX && (id == prev || (prevAnc[wIdx] & wBit)))
                        continue;
                    const auto& pred = plan.tasks[id];
                    waits.push_back({pred.thread, pred.step});
                    waitPenalty += edgeLatency(groups[id], pred.thread, u, t);
                }
            } else {
                progress = known[t];
                for (auto id : predecessors) {
                    const auto& pred = plan.tasks[id];
                    if (progress[pred.thread] >= pred.step)
                        continue;
                    waits.push_back({pred.thread, pred.step});
                    waitPenalty += edgeLatency(groups[id], pred.thread, u, t);
                    for (std::size_t i = 0; i < threads; ++i)
                        progress[i] = std::max(progress[i], published[id][i]);
                }
            }
            const auto score = start + refill + home + waitPenalty;
            if (score < best) {
                if (!useBitsetWaits)
                    selected = progress;
                task.waits = waits;
                task.thread = t;
                best = score;
                bestStart = start;
                finish[u] = start + (hasGuide ? uint64_t{0} : refill) + uExec;
            }
        }

        const auto t = task.thread;
        if (bestStart > available[t])
            simWaitPass1 += bestStart - available[t];
        available[t] = finish[u];
        work[t] += task.cost;
        if (useBitsetWaits) {
            task.step = ++threadStep[t];
            auto* dst = strictAnc.data() + static_cast<std::size_t>(task.id) * bitWords;
            std::copy(baseAnc.begin(), baseAnc.end(), dst);
            if (const auto prev = lastTask[t]; prev != UINT32_MAX) {
                const auto* prevAnc = strictAnc.data() + static_cast<std::size_t>(prev) * bitWords;
                for (std::size_t w = 0; w < bitWords; ++w)
                    dst[w] |= prevAnc[w];
                dst[prev / 64] |= uint64_t{1} << (prev % 64);
            }
            for (auto pid : predecessors)
                dst[pid / 64] |= uint64_t{1} << (pid % 64);
            lastTask[t] = task.id;
        } else {
            task.step = ++selected[t];
            known[t] = selected;
            published.push_back(std::move(selected));
        }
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
                ready.emplace(schedPrio[v], v);
    }

    // Re-evaluate Pass-1 makespan under the exact same no-refill latency model used by Pass-2.
    uint64_t makespanPass1 = 0;
    {
        std::vector<uint64_t> avail1(threads, 0), fin1(n, 0);
        for (auto u : groups) {
            const uint32_t t = plan.tasks[assigned[u]].thread;
            uint64_t st = avail1[t];
            for (auto p : nodes[u].pred)
                st = std::max(st, fin1[p] + edgeLatency(p, plan.tasks[assigned[p]].thread, u, t));
            fin1[u] = st + execCostOf(u);
            avail1[t] = fin1[u];
        }
        makespanPass1 = avail1.empty() ? 0 : std::ranges::max(avail1);
    }
    uint64_t makespanPass2 = makespanPass1;
    uint64_t simWaitPass2 = simWaitPass1;

    // Pass 2: Discrete-Event Producer-First Per-Lane Re-Sequencing.
    // Keeps exact Pass-1 thread assignments (preserving xCCD% & L1/L2 locality) while pulling
    // urgent short cross-CCD/cross-core producers ahead of local sinks on each thread's lane!
    if (options.producerFirstLanes && threads > 1 && numTasks > threads && useBitsetWaits) {
        std::vector<uint32_t> fixedThread(n, 0);
        for (auto u : groups)
            fixedThread[u] = plan.tasks[assigned[u]].thread;

        // Compute exact post-assignment communication-aware top/bottom levels & remote consumer depth.
        std::vector<uint64_t> postCommTop(n, 0);
        for (auto u : dag.order) {
            const auto tu = fixedThread[u];
            uint64_t maxArr = 0;
            for (auto p : nodes[u].pred)
                maxArr = std::max(maxArr, postCommTop[p] + execCostOf(p) + edgeLatency(p, fixedThread[p], u, tu));
            postCommTop[u] = maxArr;
        }
        std::vector<uint64_t> postCommBottom(n, 0);
        std::vector<uint64_t> remoteDepth(n, 0);
        std::vector<uint8_t> hasRemoteCcd(n, 0);
        for (auto it = dag.order.rbegin(); it != dag.order.rend(); ++it) {
            const auto u = *it;
            const auto tu = fixedThread[u];
            uint64_t maxS = 0;
            uint64_t maxRem = 0;
            for (auto v : nodes[u].succ) {
                const auto tv = fixedThread[v];
                const auto lat = edgeLatency(u, tu, v, tv);
                const auto cand = postCommBottom[v] + lat;
                maxS = std::max(maxS, cand);
                if (tv != tu) {
                    maxRem = std::max(maxRem, cand);
                    if (ccdOf(tv) != ccdOf(tu))
                        hasRemoteCcd[u] = 1;
                }
            }
            postCommBottom[u] = execCostOf(u) + maxS;
            remoteDepth[u] = maxRem;
        }

        // Slack-aware priority (bottom - top) + bounded remote-producer urgency; cold sinks last.
        // Never overrides a dramatically higher critical-path task with a low-criticality node.
        using LaneKey = std::tuple<int64_t, uint64_t, NodeId>;
        const auto laneKeyOf = [&](NodeId u) -> LaneKey {
            const bool coldSink = nodes[u].succ.empty() && nodes[u].coldSystemTask;
            if (coldSink)
                return {std::numeric_limits<int64_t>::min() / 2, postCommBottom[u], n - u};
            int64_t prio = static_cast<int64_t>(postCommBottom[u]) - static_cast<int64_t>(postCommTop[u]);
            if (hasRemoteCcd[u]) {
                prio += static_cast<int64_t>(commInter);
                if (execCostOf(u) <= meanExecCost) prio += static_cast<int64_t>(commInter);
            } else if (remoteDepth[u] > 0) {
                prio += static_cast<int64_t>(commIntra);
            }
            return {prio, postCommBottom[u], n - u};
        };

        using PendingEntry = std::pair<uint64_t, NodeId>; // (readyTime, u)
        using ReadyEntry = std::pair<LaneKey, NodeId>;
        std::vector<std::priority_queue<PendingEntry, std::vector<PendingEntry>, std::greater<>>> threadPending(threads);
        std::vector<std::priority_queue<ReadyEntry>> threadReady(threads);

        std::vector<uint64_t> readyTime(n, 0);
        std::vector<uint64_t> avail2(threads, 0);
        std::vector<uint64_t> finish2(n, 0);
        Ids rem2(n, 0);
        for (auto u : dag.order) {
            rem2[u] = nodes[u].pred.size();
            if (rem2[u] == 0)
                threadPending[fixedThread[u]].emplace(0, u);
        }

        std::vector<MTask> tasks2;
        tasks2.reserve(numTasks);
        Ids groups2;
        groups2.reserve(numTasks);
        Ids assigned2(n, 0);
        Ids wave2(n, 0);
        Ids last2(threads, 0);
        std::ranges::fill(strictAnc, 0);
        std::ranges::fill(lastTask, UINT32_MAX);
        std::ranges::fill(threadStep, 0);
        std::size_t crossWaits2 = 0;
        simWaitPass2 = 0;

        for (std::size_t seq = 0; seq < numTasks; ++seq) {
            // Find globally earliest thread with a runnable or pending-ready task.
            uint32_t pickT = UINT32_MAX;
            uint64_t pickTime = UINT64_MAX;
            for (uint32_t t = 0; t < threads; ++t) {
                while (!threadPending[t].empty() && threadPending[t].top().first <= avail2[t]) {
                    const auto u = threadPending[t].top().second;
                    threadPending[t].pop();
                    threadReady[t].emplace(laneKeyOf(u), u);
                }
                uint64_t tNext = UINT64_MAX;
                if (!threadReady[t].empty())
                    tNext = avail2[t];
                else if (!threadPending[t].empty())
                    tNext = threadPending[t].top().first;
                if (tNext < pickTime) {
                    pickTime = tNext;
                    pickT = t;
                }
            }
            if (pickT == UINT32_MAX)
                break;
            if (pickTime > avail2[pickT]) {
                simWaitPass2 += pickTime - avail2[pickT];
                avail2[pickT] = pickTime;
            }
            while (!threadPending[pickT].empty() && threadPending[pickT].top().first <= avail2[pickT]) {
                const auto u = threadPending[pickT].top().second;
                threadPending[pickT].pop();
                threadReady[pickT].emplace(laneKeyOf(u), u);
            }
            const auto u = threadReady[pickT].top().second;
            threadReady[pickT].pop();

            const auto& group = nodes[u];
            auto& task = tasks2.emplace_back();
            task.id = static_cast<uint32_t>(tasks2.size() - 1);
            assigned2[u] = task.id;
            task.thread = pickT;
            task.cost = group.cost;
            task.homeCcd = usedHierarchical ? static_cast<uint32_t>(group.ccd) : 0u;
            task.bLevel = postCommBottom[u];

            Ids predecessors;
            predecessors.reserve(group.pred.size());
            for (auto p : group.pred)
                predecessors.push_back(assigned2[p]);
            std::ranges::sort(predecessors, std::greater{});

            std::ranges::fill(baseAnc, 0);
            for (auto pid : predecessors) {
                const auto* src = strictAnc.data() + static_cast<std::size_t>(pid) * bitWords;
                for (std::size_t w = 0; w < bitWords; ++w)
                    baseAnc[w] |= src[w];
            }
            const auto prev = lastTask[pickT];
            const uint64_t* prevAnc = prev != UINT32_MAX
                ? strictAnc.data() + static_cast<std::size_t>(prev) * bitWords
                : nullptr;
            for (auto id : predecessors) {
                const auto wIdx = id / 64;
                const auto wBit = uint64_t{1} << (id % 64);
                if (baseAnc[wIdx] & wBit)
                    continue;
                if (prev != UINT32_MAX && (id == prev || (prevAnc[wIdx] & wBit)))
                    continue;
                const auto& pred = tasks2[id];
                task.waits.push_back({pred.thread, pred.step});
            }

            task.step = ++threadStep[pickT];
            auto* dst = strictAnc.data() + static_cast<std::size_t>(task.id) * bitWords;
            std::copy(baseAnc.begin(), baseAnc.end(), dst);
            if (prev != UINT32_MAX) {
                for (std::size_t w = 0; w < bitWords; ++w)
                    dst[w] |= prevAnc[w];
                dst[prev / 64] |= uint64_t{1} << (prev % 64);
            }
            for (auto pid : predecessors)
                dst[pid / 64] |= uint64_t{1} << (pid % 64);
            lastTask[pickT] = task.id;
            crossWaits2 += task.waits.size();

            finish2[u] = avail2[pickT] + execCostOf(u);
            avail2[pickT] = finish2[u];

            auto& rank = last2[pickT];
            for (auto pred : group.pred)
                rank = std::max(rank, wave2[pred] + (tasks2[assigned2[pred]].thread > pickT));
            wave2[u] = rank;
            groups2.push_back(u);

            for (auto v : group.succ) {
                const auto arrival = finish2[u] + edgeLatency(u, pickT, v, fixedThread[v]);
                readyTime[v] = std::max(readyTime[v], arrival);
                if (!--rem2[v])
                    threadPending[fixedThread[v]].emplace(readyTime[v], v);
            }
        }
        if (groups2.size() == numTasks) {
            makespanPass2 = avail2.empty() ? 0 : std::ranges::max(avail2);
            if (makespanPass2 < makespanPass1 ||
                (makespanPass2 == makespanPass1 && simWaitPass2 < simWaitPass1)) {
                plan.tasks = std::move(tasks2);
                plan.crossThreadWaits = crossWaits2;
                assigned = std::move(assigned2);
                wave = std::move(wave2);
                groups = std::move(groups2);
            }
        }
    }

    // W4.1 / W5.0: Scenario-Based Cross-CCD Placement Repair (C >= 2) & Local Lane Optimizer (C >= 1).
    // Optimizes J = 0.65 * E[M_r] + 0.25 * P95(M_r) + 0.10 * max_wl E_wl[M_r] across all K
    // measured workload scenarios, strictly preserving acyclicity and capping cross-CCD edges.
    if (useScenarioSchedule && threads > 1 && numTasks > threads &&
        useBitsetWaits && model && model->scenarioCount() >= 2) {
        const std::size_t K = model->scenarioCount();
        const auto wls = model->scenarioWorkloads();
        std::unordered_map<std::string, uint32_t> wlMap;
        std::vector<uint32_t> wlOf(K, 0);
        for (std::size_t r = 0; r < K; ++r) {
            const std::string& name = r < wls.size() ? wls[r] : std::string("default");
            auto [it, fresh] = wlMap.emplace(name, static_cast<uint32_t>(wlMap.size()));
            wlOf[r] = it->second;
        }
        const std::size_t numWl = std::max<std::size_t>(1, wlMap.size());
        std::vector<double> scenQ(K, 1.0 / static_cast<double>(K));
        {
            const auto rawQ = model->scenarioWorkloadWeights();
            if (rawQ.size() == K) {
                double sumQ = 0.0;
                for (std::size_t r = 0; r < K; ++r)
                    if (std::isfinite(rawQ[r]) && rawQ[r] > 0.0) sumQ += rawQ[r];
                if (sumQ > 0.0) {
                    for (std::size_t r = 0; r < K; ++r)
                        scenQ[r] = (std::isfinite(rawQ[r]) && rawQ[r] > 0.0) ? (rawQ[r] / sumQ) : 0.0;
                }
            }
        }
        std::vector<double> wlWeightSum(numWl, 0.0);
        for (std::size_t r = 0; r < K; ++r) wlWeightSum[wlOf[r]] += scenQ[r];

        // Dense indexing 0..M-1 over coarsened tasks in `groups`.
        const std::size_t M = numTasks;
        std::vector<NodeId> idxToNode(groups.begin(), groups.end());
        std::vector<uint32_t> nodeToIdx(n, UINT32_MAX);
        for (uint32_t i = 0; i < M; ++i) nodeToIdx[idxToNode[i]] = i;

        std::vector<std::vector<uint32_t>> dPred(M), dSucc(M);
        std::vector<uint8_t> isFast(M, 0);
        for (uint32_t i = 0; i < M; ++i) {
            const auto u = idxToNode[i];
            isFast[i] = (nodes[u].eventClass == EventClass::FastClock) ? 1 : 0;
            for (auto p : nodes[u].pred) dPred[i].push_back(nodeToIdx[p]);
            for (auto v : nodes[u].succ) dSucc[i].push_back(nodeToIdx[v]);
        }

        // Phase-4 P4.1: Reuse canonical clamped `scenAudit.dur` (fixes M3 unclamped coldSystemTask
        // discrepancy!) and build per-task 4D multi-workload fixed-point load vectors.
        std::vector<uint32_t> dur(M * K, 1);
        std::vector<double> meanDur(M, 1.0);
        const bool useCanonicalScen = (scenAudit.K == K && scenAudit.numOrig == n && !scenAudit.dur.empty());
        const bool use4DW41 = options.multiWlBalance && useCanonicalScen && !scenAudit.nodeLoad4.empty();
        const std::size_t numDimsW41 = use4DW41 ? scenAudit.numDims : 1;
        std::vector<Load4> taskLoad4(M);
        std::vector<uint64_t> tmpScen(K);
        double baseFastWork = 0.0;
        for (uint32_t i = 0; i < M; ++i) {
            const auto u = idxToNode[i];
            std::vector<uint64_t> sumScen(K, 0);
            Load4 ld{};
            for (auto member : nodes[u].members) {
                if (useCanonicalScen && member < scenAudit.numOrig) {
                    const uint32_t* row = scenAudit.dur.data() + static_cast<std::size_t>(member) * K;
                    for (std::size_t r = 0; r < K; ++r)
                        sumScen[r] += row[r];
                    if (use4DW41 && member < scenAudit.nodeLoad4.size())
                        ld.add(scenAudit.nodeLoad4[member], numDimsW41);
                } else {
                    const uint64_t sc = computeNodeCost(graph, schedule.nodes[member]);
                    const uint64_t maxSane = std::max<uint64_t>(sc * 8, 65536);
                    model->nodeScenarioWeights(sc, schedule.nodes[member].members, tmpScen);
                    for (std::size_t r = 0; r < K; ++r)
                        sumScen[r] += std::clamp<uint64_t>(tmpScen[r], 1, maxSane);
                }
            }
            const uint64_t minClusterDur = std::max<uint64_t>(1, (nodes[u].members.size() + 7) / 8);
            double sm = 0.0;
            for (std::size_t r = 0; r < K; ++r) {
                const uint32_t d = static_cast<uint32_t>(
                    std::min<uint64_t>(std::max<uint64_t>(minClusterDur, sumScen[r]), UINT32_MAX / 4));
                dur[static_cast<std::size_t>(i) * K + r] = d;
                sm += scenQ[r] * static_cast<double>(d);
            }
            meanDur[i] = sm;
            if (!use4DW41 || !ld.anyPositive(numDimsW41))
                ld.v[0] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(sm * 16.0)));
            taskLoad4[i] = ld;
            if (isFast[i]) baseFastWork += sm;
        }

        // Initialize current threadOf & laneOrder from Pass-1/Pass-2 winning schedule.
        std::vector<uint32_t> curThread(M, 0);
        std::vector<std::vector<uint32_t>> curLanes(threads);
        for (uint32_t i = 0; i < M; ++i) {
            const auto& tk = plan.tasks[assigned[idxToNode[i]]];
            curThread[i] = tk.thread;
        }
        {
            std::vector<std::pair<uint32_t, uint32_t>> stepIdx;
            stepIdx.reserve(M);
            for (uint32_t i = 0; i < M; ++i)
                stepIdx.emplace_back(plan.tasks[assigned[idxToNode[i]]].step, i);
            std::ranges::sort(stepIdx);
            for (auto [_, i] : stepIdx)
                curLanes[curThread[i]].push_back(i);
        }

        struct EvalResult {
            bool acyclic = false;
            double J = 1e30;
            double meanM = 0.0;
            double p95M = 0.0;
            double maxWlM = 0.0;
            double physWorkOverT = 0.0;
        };
        std::vector<uint32_t> prevOnLane(M, UINT32_MAX), nextOnLane(M, UINT32_MAX);
        std::vector<uint32_t> indegA(M, 0), augTopo;
        augTopo.reserve(M);
        std::vector<uint32_t> F(M * K, 0);
        std::vector<uint32_t> Mvec(K, 0);
        std::vector<std::pair<uint32_t, double>> Mweighted(K);
        std::vector<uint32_t> argMaxTask(K, 0);
        std::vector<double> wlSum(numWl, 0.0);

        auto evalAugDag = [&](const std::vector<uint32_t>& thr,
                              const std::vector<std::vector<uint32_t>>& lanes,
                              std::vector<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>>* blockingLaneEdges = nullptr) -> EvalResult {
            EvalResult res;
            std::ranges::fill(prevOnLane, UINT32_MAX);
            std::ranges::fill(nextOnLane, UINT32_MAX);
            for (uint32_t t = 0; t < threads; ++t) {
                const auto& ln = lanes[t];
                for (std::size_t k = 0; k < ln.size(); ++k) {
                    if (k > 0) prevOnLane[ln[k]] = ln[k - 1];
                    if (k + 1 < ln.size()) nextOnLane[ln[k]] = ln[k + 1];
                }
            }
            augTopo.clear();
            for (uint32_t i = 0; i < M; ++i) {
                uint32_t d = static_cast<uint32_t>(dPred[i].size());
                if (prevOnLane[i] != UINT32_MAX) ++d;
                indegA[i] = d;
                if (d == 0) augTopo.push_back(i);
            }
            for (std::size_t q = 0; q < augTopo.size(); ++q) {
                const auto u = augTopo[q];
                for (auto v : dSucc[u])
                    if (--indegA[v] == 0) augTopo.push_back(v);
                if (const auto nxt = nextOnLane[u]; nxt != UINT32_MAX)
                    if (--indegA[nxt] == 0) augTopo.push_back(nxt);
            }
            if (augTopo.size() != M)
                return res;
            res.acyclic = true;

            std::ranges::fill(Mvec, 0);
            double commWork = 0.0;
            for (auto u : augTopo) {
                const uint32_t tu = thr[u];
                const uint32_t* dU = dur.data() + static_cast<std::size_t>(u) * K;
                uint32_t* fU = F.data() + static_cast<std::size_t>(u) * K;
                if (const auto pl = prevOnLane[u]; pl != UINT32_MAX) {
                    const uint32_t* fPl = F.data() + static_cast<std::size_t>(pl) * K;
                    std::copy(fPl, fPl + K, fU);
                } else {
                    std::fill(fU, fU + K, 0);
                }
                for (auto p : dPred[u]) {
                    const uint32_t lat = static_cast<uint32_t>(
                        edgeLatency(idxToNode[p], thr[p], idxToNode[u], tu));
                    if (lat > 0 && isFast[u])
                        commWork += static_cast<double>(lat) * 0.25;
                    const uint32_t* fP = F.data() + static_cast<std::size_t>(p) * K;
                    for (std::size_t r = 0; r < K; ++r) {
                        const uint32_t arr = fP[r] + lat;
                        if (arr > fU[r]) fU[r] = arr;
                    }
                }
                if (isFast[u]) {
                    for (std::size_t r = 0; r < K; ++r) {
                        const uint32_t fin = fU[r] + dU[r];
                        fU[r] = fin;
                        if (fin > Mvec[r]) {
                            Mvec[r] = fin;
                            argMaxTask[r] = u;
                        }
                    }
                } else {
                    for (std::size_t r = 0; r < K; ++r) fU[r] += dU[r];
                }
            }

            std::ranges::fill(wlSum, 0.0);
            double sumM = 0.0;
            for (std::size_t r = 0; r < K; ++r) {
                const double q = scenQ[r];
                sumM += q * static_cast<double>(Mvec[r]);
                wlSum[wlOf[r]] += q * static_cast<double>(Mvec[r]);
                Mweighted[r] = {Mvec[r], q};
            }
            std::ranges::sort(Mweighted, [](const auto& a, const auto& b) { return a.first < b.first; });
            res.meanM = sumM;
            // Exact weighted CVaR_0.95 (tail expectation over top 5% probability mass).
            double tailMass = 0.0, tailWeighted = 0.0;
            for (std::size_t i = K; i-- > 0;) {
                const double take = std::min(Mweighted[i].second, std::max(0.0, 0.05 - tailMass));
                tailWeighted += take * static_cast<double>(Mweighted[i].first);
                tailMass += take;
                if (tailMass >= 0.05 - 1e-12) break;
            }
            res.p95M = tailMass > 1e-12 ? (tailWeighted / tailMass) : static_cast<double>(Mweighted.back().first);
            double mxWl = 0.0;
            for (std::size_t w = 0; w < numWl; ++w)
                if (wlWeightSum[w] > 1e-12) mxWl = std::max(mxWl, wlSum[w] / wlWeightSum[w]);
            res.maxWlM = mxWl;
            res.physWorkOverT = (baseFastWork + commWork) / static_cast<double>(threads);
            // W5.1 GrhPhysicalCost01 §8.3: J_8 (0.30/0.20/0.15/0.35) vs J_64 (0.55/0.20/0.15/0.10).
            res.J = priors.wMeanMakespan * res.meanM +
                    priors.wCvar95 * res.p95M +
                    priors.wWorstWorkload * res.maxWlM +
                    priors.wTotalWorkOverT * res.physWorkOverT;

            if (blockingLaneEdges) {
                // Traceback critical paths across all K scenarios to rank blocking lane-only edges!
                std::unordered_map<uint64_t, uint32_t> laneHits;
                for (std::size_t r = 0; r < K; ++r) {
                    uint32_t cur = argMaxTask[r];
                    std::size_t steps = 0;
                    while (steps++ < M) {
                        const uint32_t startCur = F[static_cast<std::size_t>(cur) * K + r] -
                                                  dur[static_cast<std::size_t>(cur) * K + r];
                        if (startCur == 0) break;
                        uint32_t bestP = UINT32_MAX;
                        uint32_t bestArr = 0;
                        bool fromLane = false;
                        if (const auto pl = prevOnLane[cur]; pl != UINT32_MAX) {
                            bestArr = F[static_cast<std::size_t>(pl) * K + r];
                            bestP = pl;
                            fromLane = true;
                        }
                        for (auto p : dPred[cur]) {
                            const uint32_t arr = F[static_cast<std::size_t>(p) * K + r] +
                                                 static_cast<uint32_t>(
                                                     edgeLatency(idxToNode[p], thr[p], idxToNode[cur], thr[cur]));
                            if (arr >= bestArr) {
                                bestArr = arr;
                                bestP = p;
                                fromLane = false;
                            }
                        }
                        if (bestP == UINT32_MAX) break;
                        if (fromLane && isFast[bestP] && isFast[cur]) {
                            const uint64_t key = (static_cast<uint64_t>(bestP) << 32) | cur;
                            ++laneHits[key];
                        }
                        cur = bestP;
                    }
                }
                blockingLaneEdges->clear();
                blockingLaneEdges->reserve(laneHits.size());
                for (const auto& [k, hits] : laneHits) {
                    const uint32_t a = static_cast<uint32_t>(k >> 32);
                    const uint32_t b = static_cast<uint32_t>(k & 0xffffffffULL);
                    blockingLaneEdges->emplace_back(hits, thr[a], a, b);
                }
                std::ranges::sort(*blockingLaneEdges, [](const auto& x, const auto& y) {
                    if (std::get<0>(x) != std::get<0>(y)) return std::get<0>(x) > std::get<0>(y);
                    return std::tuple{std::get<1>(x), std::get<2>(x), std::get<3>(x)} <
                           std::tuple{std::get<1>(y), std::get<2>(y), std::get<3>(y)};
                });
            }
            return res;
        };

        auto countXccdEdges = [&](const std::vector<uint32_t>& thr) -> std::size_t {
            std::size_t cnt = 0;
            for (uint32_t u = 0; u < M; ++u) {
                const auto cu = ccdOf(thr[u]);
                for (auto v : dSucc[u])
                    if (ccdOf(thr[v]) != cu) ++cnt;
            }
            return cnt;
        };

        // Helper: find best acyclic insertion position for task `u` inside `targetLane` using `augTopoPos`.
        std::vector<uint32_t> topoPosA(M, 0);
        auto refreshTopoPos = [&]() {
            for (uint32_t idx = 0; idx < augTopo.size(); ++idx)
                topoPosA[augTopo[idx]] = idx;
        };
        auto insertPosFor = [&](uint32_t u, const std::vector<uint32_t>& ln) -> std::size_t {
            const uint32_t posU = topoPosA[u];
            std::size_t pos = 0;
            while (pos < ln.size() && topoPosA[ln[pos]] < posU) ++pos;
            return pos;
        };

        std::vector<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>> blocking;
        auto curEval = evalAugDag(curThread, curLanes, &blocking);
        const auto initEval = curEval;
        const std::size_t initXccd = countXccdEdges(curThread);
        std::size_t curXccd = initXccd;
        const std::size_t maxXccd = initXccd + std::max<std::size_t>(8, initXccd / 100);
        std::size_t repairMoves = 0;
        std::size_t laneMoves = 0;

        if (curEval.acyclic) {
            // Stage 1: Phase-4 4D Multi-Workload + Scenario-Aware Cross-CCD Placement Repair (C >= 2).
            const std::size_t C = usedHierarchical ? (threads / coresPerCcd) : 1;
            std::vector<double> ccdMeanWork(C, 0.0), threadMeanWork(threads, 0.0);
            std::vector<Load4> ccdLoad4(C);
            for (uint32_t i = 0; i < M; ++i) {
                if (!isFast[i]) continue;
                const auto ci = ccdOf(curThread[i]);
                ccdMeanWork[ci] += meanDur[i];
                ccdLoad4[ci].add(taskLoad4[i], numDimsW41);
                threadMeanWork[curThread[i]] += meanDur[i];
            }
            const auto [w41RatioNum, w41RatioDen] = quantizeRatio(options.ccdRatioMax);
            auto worst4DState = [&]() {
                std::size_t wDim = 0;
                double wRatio = 1.0;
                std::size_t cHi = 0, cLo = 0;
                for (std::size_t d = 0; d < numDimsW41; ++d) {
                    uint64_t lo = UINT64_MAX, hi = 0;
                    std::size_t iLo = 0, iHi = 0;
                    for (std::size_t c = 0; c < C; ++c) {
                        if (ccdLoad4[c].v[d] < lo) { lo = ccdLoad4[c].v[d]; iLo = c; }
                        if (ccdLoad4[c].v[d] > hi) { hi = ccdLoad4[c].v[d]; iHi = c; }
                    }
                    const double r = lo > 0 ? (static_cast<double>(hi) / static_cast<double>(lo)) : (hi > 0 ? 1e6 : 1.0);
                    if (r > wRatio) {
                        wRatio = r;
                        wDim = d;
                        cHi = iHi;
                        cLo = iLo;
                    }
                }
                return std::tuple{wDim, wRatio, cHi, cLo};
            };
            const std::size_t maxRepairSteps = options.multiWlBalance ? 48 : 24;
            for (std::size_t step = 0; C >= 2 && step < maxRepairSteps; ++step) {
                refreshTopoPos();
                double totW = 0.0, maxW = 0.0;
                std::size_t cMaxMean = 0, cMinMean = 0;
                double minW = 1e30;
                for (std::size_t c = 0; c < C; ++c) {
                    totW += ccdMeanWork[c];
                    if (ccdMeanWork[c] > maxW) { maxW = ccdMeanWork[c]; cMaxMean = c; }
                    if (ccdMeanWork[c] < minW) { minW = ccdMeanWork[c]; cMinMean = c; }
                }
                const double avgW = totW / static_cast<double>(C);
                const auto [wDim, wRatio, cMax4, cMin4] = worst4DState();
                const bool need4DFix = options.multiWlBalance &&
                    !exactRatioLe(ccdLoad4[cMax4].v[wDim], ccdLoad4[cMin4].v[wDim], w41RatioNum, w41RatioDen);
                const bool needMeanFix = (avgW > 0.0 && maxW / avgW > 1.06);
                if (!need4DFix && !needMeanFix)
                    break;
                const std::size_t cMax = need4DFix ? cMax4 : cMaxMean;
                const std::size_t cMin = need4DFix ? cMin4 : cMinMean;
                if (cMax == cMin) break;

                // Pick least-loaded core on cMin.
                uint32_t dstT = static_cast<uint32_t>(cMin * coresPerCcd);
                for (uint32_t t = dstT + 1; t < static_cast<uint32_t>((cMin + 1) * coresPerCcd); ++t)
                    if (threadMeanWork[t] < threadMeanWork[dstT]) dstT = t;

                // Rank FastClock tasks on cMax by lowest delta xCCD edges & meaningful work on target dim.
                const int64_t maxDx = need4DFix ? 6 : 2;
                struct RepairCand { int64_t deltaX; double w; uint32_t u; };
                std::vector<RepairCand> cands;
                for (uint32_t u = 0; u < M; ++u) {
                    if (!isFast[u] || nodes[idxToNode[u]].ccdLocked || ccdOf(curThread[u]) != cMax) continue;
                    const uint64_t wDimTask = taskLoad4[u].v[wDim];
                    if (need4DFix) {
                        if (wDimTask < 160 || ccdLoad4[cMin].v[wDim] + wDimTask >= ccdLoad4[cMax].v[wDim])
                            continue;
                    } else {
                        if (meanDur[u] < 50.0 || ccdMeanWork[cMin] + meanDur[u] >= ccdMeanWork[cMax])
                            continue;
                    }
                    int64_t dx = 0;
                    for (auto p : dPred[u]) {
                        const auto cp = ccdOf(curThread[p]);
                        if (cp == cMax) ++dx;
                        if (cp == cMin) --dx;
                    }
                    for (auto v : dSucc[u]) {
                        const auto cv = ccdOf(curThread[v]);
                        if (cv == cMax) ++dx;
                        if (cv == cMin) --dx;
                    }
                    if (dx <= maxDx && static_cast<int64_t>(curXccd) + dx <= static_cast<int64_t>(maxXccd))
                        cands.push_back({dx, need4DFix ? static_cast<double>(wDimTask) : meanDur[u], u});
                }
                if (cands.empty()) break;
                std::ranges::sort(cands, [](const RepairCand& a, const RepairCand& b) {
                    if (a.deltaX != b.deltaX) return a.deltaX < b.deltaX;
                    if (a.w != b.w) return a.w > b.w;
                    return a.u < b.u;
                });

                bool accepted = false;
                const auto tryN = std::min<std::size_t>(need4DFix ? 8 : 4, cands.size());
                for (std::size_t ci = 0; ci < tryN; ++ci) {
                    const uint32_t u = cands[ci].u;
                    const uint32_t oldT = curThread[u];
                    auto& oldLn = curLanes[oldT];
                    const auto oldPos = static_cast<std::size_t>(std::ranges::find(oldLn, u) - oldLn.begin());
                    if (oldPos >= oldLn.size()) continue;
                    oldLn.erase(oldLn.begin() + static_cast<std::ptrdiff_t>(oldPos));
                    auto& dstLn = curLanes[dstT];
                    const auto insPos = insertPosFor(u, dstLn);
                    dstLn.insert(dstLn.begin() + static_cast<std::ptrdiff_t>(insPos), u);
                    curThread[u] = dstT;

                    const auto candEval = evalAugDag(curThread, curLanes);
                    bool acceptCand = false;
                    if (candEval.acyclic) {
                        if (candEval.J + 1.0 < curEval.J) {
                            acceptCand = true;
                        } else if (need4DFix && candEval.J <= curEval.J + 1.0) {
                            // Verify move strictly improves worst 4D ratio without exceeding J guard.
                            ccdLoad4[cMax].sub(taskLoad4[u], numDimsW41);
                            ccdLoad4[cMin].add(taskLoad4[u], numDimsW41);
                            const auto [_, newRatio, __, ___] = worst4DState();
                            ccdLoad4[cMin].sub(taskLoad4[u], numDimsW41);
                            ccdLoad4[cMax].add(taskLoad4[u], numDimsW41);
                            if (newRatio + 1e-4 < wRatio)
                                acceptCand = true;
                        }
                    }
                    if (acceptCand) {
                        curEval = candEval;
                        curXccd = static_cast<std::size_t>(static_cast<int64_t>(curXccd) + cands[ci].deltaX);
                        ccdMeanWork[cMax] -= meanDur[u];
                        ccdMeanWork[cMin] += meanDur[u];
                        ccdLoad4[cMax].sub(taskLoad4[u], numDimsW41);
                        ccdLoad4[cMin].add(taskLoad4[u], numDimsW41);
                        threadMeanWork[oldT] -= meanDur[u];
                        threadMeanWork[dstT] += meanDur[u];
                        ++repairMoves;
                        accepted = true;
                        break;
                    }
                    // Revert.
                    dstLn.erase(dstLn.begin() + static_cast<std::ptrdiff_t>(insPos));
                    oldLn.insert(oldLn.begin() + static_cast<std::ptrdiff_t>(oldPos), u);
                    curThread[u] = oldT;
                }
                if (!accepted) break;
            }

            // Stage 2: Scenario-Aware Augmented-DAG Lane-Order Local Search (same-lane swap + intra-CCD move).
            // C2.3: Raised from 64 (which saturated every run!) to 256 rounds with step-balance preference.
            for (std::size_t round = 0; round < 256; ++round) {
                curEval = evalAugDag(curThread, curLanes, &blocking);
                refreshTopoPos();
                if (blocking.empty()) break;

                bool improved = false;
                const auto tryEdges = std::min<std::size_t>(12, blocking.size());
                for (std::size_t ei = 0; ei < tryEdges && !improved; ++ei) {
                    const auto [hits, t, a, b] = blocking[ei];
                    if (hits == 0) break;
                    auto& ln = curLanes[t];
                    const auto posA = static_cast<std::size_t>(std::ranges::find(ln, a) - ln.begin());
                    const auto posB = static_cast<std::size_t>(std::ranges::find(ln, b) - ln.begin());
                    if (posA >= ln.size() || posB >= ln.size() || posA + 1 != posB) continue;

                    // Move 1: Swap (a, b) -> (b, a) on the same lane t.
                    std::swap(ln[posA], ln[posB]);
                    const auto swapEval = evalAugDag(curThread, curLanes);
                    if (swapEval.acyclic && swapEval.J + 1.0 < curEval.J) {
                        curEval = swapEval;
                        ++laneMoves;
                        improved = true;
                        break;
                    }
                    std::swap(ln[posA], ln[posB]);

                    // Move 2: Offload blocker `a` or blocked `b` onto least-loaded other core `t'`
                    // in the SAME CCD (0 cross-CCD edge growth!), preferring balanced step counts.
                    const std::size_t myCcd = ccdOf(t);
                    const uint32_t ccdEndT = static_cast<uint32_t>(
                        std::min<std::size_t>(threads, (myCcd + 1) * coresPerCcd));
                    uint32_t altT = UINT32_MAX;
                    double bestScore = 1e30;
                    for (uint32_t candT = static_cast<uint32_t>(myCcd * coresPerCcd);
                         candT < ccdEndT; ++candT) {
                        if (candT == t) continue;
                        const double candScore = threadMeanWork[candT] + 32.0 * static_cast<double>(curLanes[candT].size());
                        if (candScore < bestScore) {
                            bestScore = candScore;
                            altT = candT;
                        }
                    }
                    if (altT != UINT32_MAX) {
                        for (auto [candTask, candPos] : {std::pair{a, posA}, std::pair{b, posB}}) {
                            ln.erase(ln.begin() + static_cast<std::ptrdiff_t>(candPos));
                            auto& altLn = curLanes[altT];
                            const auto insPos = insertPosFor(candTask, altLn);
                            altLn.insert(altLn.begin() + static_cast<std::ptrdiff_t>(insPos), candTask);
                            curThread[candTask] = altT;
                            const auto moveEval = evalAugDag(curThread, curLanes);
                            if (moveEval.acyclic && moveEval.J + 1.0 < curEval.J) {
                                curEval = moveEval;
                                threadMeanWork[t] -= meanDur[candTask];
                                threadMeanWork[altT] += meanDur[candTask];
                                ++laneMoves;
                                improved = true;
                                break;
                            }
                            altLn.erase(altLn.begin() + static_cast<std::ptrdiff_t>(insPos));
                            ln.insert(ln.begin() + static_cast<std::ptrdiff_t>(candPos), candTask);
                            curThread[candTask] = t;
                        }
                    }
                }
                if (!improved) break;
            }

            // Phase-6 P6C.2 Stage 2b: Tiny Cross-CCD Blocker Early-Bubble-Up!
            // Pulls tiny tasks feeding remote CCDs (meanDur <= 400, xccdOut > 0) earlier past
            // immediately preceding non-xCCD local tasks on the same lane whenever acyclic and
            // non-degrading to J (guarantees zero extra xCCD edges and prevents Step=43 stalls!).
            if (usedHierarchical) {
                const bool isLargeHier = options.coresPerCcd > 0 && threads / options.coresPerCcd >= 4;
                std::vector<uint32_t> xccdOutCnt(M, 0);
                for (uint32_t i = 0; i < M; ++i) {
                    const auto ci = ccdOf(curThread[i]);
                    for (auto v : dSucc[i])
                        if (ccdOf(curThread[v]) != ci) ++xccdOutCnt[i];
                }
                std::size_t bubbleBudget = 128;
                for (uint32_t t = 0; t < threads && bubbleBudget > 0; ++t) {
                    auto& ln = curLanes[t];
                    for (std::size_t pos = 1; pos < ln.size() && bubbleBudget > 0; ++pos) {
                        const uint32_t u = ln[pos];
                        const bool tinyXccd = isFast[u] && xccdOutCnt[u] > 0 && meanDur[u] <= 400.0;
                        const bool activeRoot = isLargeHier && isFast[u] && dPred[u].empty() && !dSucc[u].empty() &&
                                                (meanDur[u] >= 1000.0 || xccdOutCnt[u] > 0);
                        if (!tinyXccd && !activeRoot) continue;
                        std::size_t p = pos;
                        while (p > 0 && bubbleBudget > 0) {
                            const uint32_t prev = ln[p - 1];
                            if (activeRoot && dPred[prev].empty() && !dSucc[prev].empty() &&
                                (meanDur[prev] >= meanDur[u] || xccdOutCnt[prev] > xccdOutCnt[u]))
                                break;
                            if (!activeRoot && xccdOutCnt[prev] > 0 && xccdOutCnt[prev] >= xccdOutCnt[u]) break;
                            // Quick direct-edge acyclicity screen before full eval.
                            if (std::ranges::find(dPred[u], prev) != dPred[u].end()) break;
                            std::swap(ln[p - 1], ln[p]);
                            const auto bEval = evalAugDag(curThread, curLanes);
                            if (bEval.acyclic && bEval.J <= curEval.J + 2.0) {
                                curEval = bEval;
                                ++laneMoves;
                                --bubbleBudget;
                                --p;
                            } else {
                                std::swap(ln[p - 1], ln[p]);
                                break;
                            }
                        }
                    }
                }
            }

            // Rebuild exact bitset-reduced plan from winning augmented DAG & freeze immutable schedule!
            curEval = evalAugDag(curThread, curLanes);
            if (curEval.acyclic && augTopo.size() == M) {
                std::vector<MTask> tasksW4;
                tasksW4.reserve(M);
                Ids groupsW4;
                groupsW4.reserve(M);
                Ids assignedW4(n, 0);
                Ids waveW4(n, 0);
                Ids lastW4(threads, 0);
                std::ranges::fill(strictAnc, 0);
                std::ranges::fill(lastTask, UINT32_MAX);
                std::ranges::fill(threadStep, 0);
                std::ranges::fill(work, 0);
                std::size_t crossWaitsW4 = 0;

                // Recompute exact communication-aware bLevel (with +370t/edge xCCD fanout bonus) for winning threads.
                std::vector<uint64_t> winBottom(M, 0);
                for (auto it = augTopo.rbegin(); it != augTopo.rend(); ++it) {
                    const auto i = *it;
                    uint64_t maxS = 0;
                    uint64_t xOut = 0;
                    const auto ci = ccdOf(curThread[i]);
                    for (auto v : dSucc[i]) {
                        if (usedHierarchical && ccdOf(curThread[v]) != ci) ++xOut;
                        maxS = std::max(maxS, winBottom[v] + edgeLatency(idxToNode[i], curThread[i], idxToNode[v], curThread[v]));
                    }
                    const uint64_t xBonus = usedHierarchical ? (uint64_t{370} * std::min<uint64_t>(xOut, 16)) : uint64_t{0};
                    winBottom[i] = static_cast<uint64_t>(std::llround(meanDur[i])) + maxS + xBonus;
                }

                for (auto i : augTopo) {
                    const auto u = idxToNode[i];
                    const uint32_t t = curThread[i];
                    auto& task = tasksW4.emplace_back();
                    task.id = static_cast<uint32_t>(tasksW4.size() - 1);
                    assignedW4[u] = task.id;
                    task.thread = t;
                    task.cost = nodes[u].cost;
                    task.homeCcd = static_cast<uint32_t>(ccdOf(t));
                    task.bLevel = winBottom[i];
                    work[t] += task.cost;

                    Ids predecessors;
                    predecessors.reserve(nodes[u].pred.size());
                    for (auto p : nodes[u].pred)
                        predecessors.push_back(assignedW4[p]);
                    std::ranges::sort(predecessors, std::greater{});

                    std::ranges::fill(baseAnc, 0);
                    for (auto pid : predecessors) {
                        const auto* src = strictAnc.data() + static_cast<std::size_t>(pid) * bitWords;
                        for (std::size_t w = 0; w < bitWords; ++w)
                            baseAnc[w] |= src[w];
                    }
                    const auto prev = lastTask[t];
                    const uint64_t* prevAnc = prev != UINT32_MAX
                        ? strictAnc.data() + static_cast<std::size_t>(prev) * bitWords
                        : nullptr;
                    for (auto id : predecessors) {
                        const auto wIdx = id / 64;
                        const auto wBit = uint64_t{1} << (id % 64);
                        if (baseAnc[wIdx] & wBit) continue;
                        if (prev != UINT32_MAX && (id == prev || (prevAnc[wIdx] & wBit))) continue;
                        const auto& pred = tasksW4[id];
                        task.waits.push_back({pred.thread, pred.step});
                    }
                    task.step = ++threadStep[t];
                    auto* dst = strictAnc.data() + static_cast<std::size_t>(task.id) * bitWords;
                    std::copy(baseAnc.begin(), baseAnc.end(), dst);
                    if (prev != UINT32_MAX) {
                        for (std::size_t w = 0; w < bitWords; ++w)
                            dst[w] |= prevAnc[w];
                        dst[prev / 64] |= uint64_t{1} << (prev % 64);
                    }
                    for (auto pid : predecessors)
                        dst[pid / 64] |= uint64_t{1} << (pid % 64);
                    lastTask[t] = task.id;
                    crossWaitsW4 += task.waits.size();

                    auto& rank = lastW4[t];
                    for (auto pred : nodes[u].pred)
                        rank = std::max(rank, waveW4[pred] + (tasksW4[assignedW4[pred]].thread > t));
                    waveW4[u] = rank;
                    groupsW4.push_back(u);
                }

                plan.tasks = std::move(tasksW4);
                plan.crossThreadWaits = crossWaitsW4;
                plan.freezeSchedule = false;
                if (const auto* frz = std::getenv("GRHSIM_FREEZE_SCHEDULE"); frz && frz[0] == '1')
                    plan.freezeSchedule = true;
                assigned = std::move(assignedW4);
                wave = std::move(waveW4);
                groups = std::move(groupsW4);

                if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
                    const double pct = initEval.J > 0.0 ? 100.0 * (initEval.J - curEval.J) / initEval.J : 0.0;
                    std::fprintf(stderr,
                                 "[mtask-dbg-w41] K=%zu J=%.1f->%.1f (-%.2f%%) mean=%.1f->%.1f p95=%.1f->%.1f maxWl=%.1f->%.1f xccd=%zu->%zu repair=%zu lane=%zu freeze=%d\n",
                                 K, initEval.J, curEval.J, pct, initEval.meanM, curEval.meanM,
                                 initEval.p95M, curEval.p95M, initEval.maxWlM, curEval.maxWlM,
                                 initXccd, curXccd, repairMoves, laneMoves, plan.freezeSchedule ? 1 : 0);
                }
            }
        }
    }

    if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
        const std::size_t C = usedHierarchical ? (threads / coresPerCcd) : 1;
        std::vector<uint64_t> ccdFastExec(C, 0), ccdFastOpt(C, 0), ccdFastStat(C, 0);
        std::vector<std::size_t> ccdFastTasks(C, 0);
        std::vector<Load4> ccdFast4D(C);
        const std::size_t dbgDims = !scenAudit.nodeLoad4.empty() ? scenAudit.numDims : 1;
        std::vector<std::size_t> laneFastTasks(threads, 0);
        for (auto u : groups) {
            if (nodes[u].eventClass == EventClass::FastClock) {
                const auto t = plan.tasks[assigned[u]].thread;
                if (t < threads) ++laneFastTasks[t];
                const auto c = ccdOf(t);
                ccdFastExec[c] += execCostOf(u);
                ccdFastOpt[c] += nodes[u].optCost;
                ccdFastStat[c] += nodes[u].cost;
                if (!scenAudit.nodeLoad4.empty()) {
                    for (auto m : nodes[u].members)
                        if (m < scenAudit.nodeLoad4.size())
                            ccdFast4D[c].add(scenAudit.nodeLoad4[m], dbgDims);
                }
                ++ccdFastTasks[c];
            }
        }
        std::vector<std::size_t> sortedLanes = laneFastTasks;
        std::ranges::sort(sortedLanes);
        const std::size_t minLaneT = sortedLanes.empty() ? 0 : sortedLanes.front();
        const std::size_t secondMinLaneT = sortedLanes.size() >= 2 ? sortedLanes[1] : minLaneT;
        const std::size_t p10LaneT = sortedLanes.empty() ? 0 : sortedLanes[sortedLanes.size() / 10];
        const std::size_t maxLaneT = sortedLanes.empty() ? 0 : sortedLanes.back();
        uint64_t minCcd = UINT64_MAX, maxCcd = 0, minOpt = UINT64_MAX, maxOpt = 0, minStat = UINT64_MAX, maxStat = 0;
        for (std::size_t c = 0; c < C; ++c) {
            minCcd = std::min(minCcd, ccdFastExec[c]); maxCcd = std::max(maxCcd, ccdFastExec[c]);
            minOpt = std::min(minOpt, ccdFastOpt[c]);  maxOpt = std::max(maxOpt, ccdFastOpt[c]);
            minStat = std::min(minStat, ccdFastStat[c]); maxStat = std::max(maxStat, ccdFastStat[c]);
        }
        std::fprintf(stderr,
                     "[mtask-dbg-sched] pass1_ms=%llu pass2_ms=%llu pass1_wait=%llu pass2_wait=%llu lane_tasks=[%zu,%zu,p10=%zu..%zu] ccd_mean_ratio=%.3f(min=%llu max=%llu) ccd_opt_ratio=%.3f ccd_stat_ratio=%.3f ccd_4d_ratios=[",
                     static_cast<unsigned long long>(makespanPass1),
                     static_cast<unsigned long long>(makespanPass2),
                     static_cast<unsigned long long>(simWaitPass1),
                     static_cast<unsigned long long>(simWaitPass2),
                     minLaneT, secondMinLaneT, p10LaneT, maxLaneT,
                     minCcd > 0 ? static_cast<double>(maxCcd) / static_cast<double>(minCcd) : 0.0,
                     static_cast<unsigned long long>(minCcd),
                     static_cast<unsigned long long>(maxCcd),
                     minOpt > 0 ? static_cast<double>(maxOpt) / static_cast<double>(minOpt) : 0.0,
                     minStat > 0 ? static_cast<double>(maxStat) / static_cast<double>(minStat) : 0.0);
        for (std::size_t d = 0; d < dbgDims; ++d) {
            uint64_t lo = UINT64_MAX, hi = 0;
            for (std::size_t c = 0; c < C; ++c) {
                lo = std::min(lo, ccdFast4D[c].v[d]);
                hi = std::max(hi, ccdFast4D[c].v[d]);
            }
            const double r = lo > 0 ? static_cast<double>(hi) / static_cast<double>(lo) : 0.0;
            std::fprintf(stderr, "%s%.3f", d ? "," : "", r);
        }
        std::fprintf(stderr, "] ccd_tasks=[");
        for (std::size_t c = 0; c < C; ++c)
            std::fprintf(stderr, "%s%zu", c ? "," : "", ccdFastTasks[c]);
        std::fprintf(stderr, "] ccd_mean=[");
        for (std::size_t c = 0; c < C; ++c)
            std::fprintf(stderr, "%s%llu", c ? "," : "", static_cast<unsigned long long>(ccdFastExec[c]));
        std::fprintf(stderr, "] ccd_4d_live=[");
        for (std::size_t c = 0; c < C; ++c)
            std::fprintf(stderr, "%s%llu", c ? "," : "",
                         static_cast<unsigned long long>(ccdFast4D[c].v[dbgDims - 1] / 16));
        std::fprintf(stderr, "]\n");

        // Exact transitive-reduced emitted ComputePlan DAG metrics (matching run_bench.py!).
        const std::size_t nEm = groups.size();
        std::vector<uint32_t> emPos(dag.nodes.size(), UINT32_MAX);
        for (std::size_t i = 0; i < nEm; ++i) emPos[groups[i]] = static_cast<uint32_t>(i);
        const std::size_t emWords = (nEm + 63) / 64;
        std::vector<uint64_t> emAnc(nEm * emWords, 0);
        std::vector<uint32_t> emDp(nEm, 1);
        std::size_t emEdges = 0, emXthr = 0, emXccd = 0;
        std::vector<uint32_t> directP;
        for (std::size_t i = 0; i < nEm; ++i) {
            const auto u = groups[i];
            directP.clear();
            for (auto p : nodes[u].pred) {
                const uint32_t pi = emPos[p];
                if (pi < i) directP.push_back(pi);
            }
            std::ranges::sort(directP);
            directP.erase(std::unique(directP.begin(), directP.end()), directP.end());
            uint64_t* myAnc = emAnc.data() + i * emWords;
            const auto dstT = plan.tasks[assigned[u]].thread;
            const auto dstC = ccdOf(dstT);
            uint32_t maxPdp = 0;
            for (uint32_t pi : directP) {
                const uint64_t* pAnc = emAnc.data() + static_cast<std::size_t>(pi) * emWords;
                myAnc[pi / 64] |= (uint64_t{1} << (pi % 64));
                for (std::size_t w = 0; w < emWords; ++w)
                    myAnc[w] |= pAnc[w];
            }
            for (uint32_t pi : directP) {
                bool redundant = false;
                for (uint32_t qi : directP) {
                    if (qi <= pi) continue;
                    if (emAnc[static_cast<std::size_t>(qi) * emWords + pi / 64] & (uint64_t{1} << (pi % 64))) {
                        redundant = true;
                        break;
                    }
                }
                if (redundant) continue;
                ++emEdges;
                const auto srcT = plan.tasks[assigned[groups[pi]]].thread;
                if (srcT != dstT) ++emXthr;
                if (ccdOf(srcT) != dstC) ++emXccd;
                maxPdp = std::max(maxPdp, emDp[pi]);
            }
            emDp[i] = maxPdp + 1;
        }
        const uint32_t emDepth = emDp.empty() ? 0 : *std::ranges::max_element(emDp);
        std::fprintf(stderr,
                     "[mtask-dbg-emitted-dag] tasks=%zu edges=%zu xThr=%zu(%.2f%%) xCCD=%zu(%.2f%%) depth=%u\n",
                     nEm, emEdges, emXthr,
                     emEdges > 0 ? 100.0 * static_cast<double>(emXthr) / static_cast<double>(emEdges) : 0.0,
                     emXccd,
                     emEdges > 0 ? 100.0 * static_cast<double>(emXccd) / static_cast<double>(emEdges) : 0.0,
                     emDepth);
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
    plan.placementMode = placementMode;
    plan.spanAudit = std::move(spanAudit);
    schedule.compute = std::move(compute);
    schedule.mtasks = std::move(plan);

    // Phase-4 P4.2: Topologically safe byte-aware intra-MTask slot packing AFTER final slotBegin.
    if (options.modeSlotOrder && usedHierarchical) {
        double minDirectProb = 0.25;
        if (const auto* v = std::getenv("GRHSIM_HOT_MIN_DIRECT_PROB"); v && v[0] != '\0') {
            char* end = nullptr;
            const double d = std::strtod(v, &end);
            if (end && end != v && std::isfinite(d) && d >= 0.0 && d <= 1.0)
                minDirectProb = d;
        }
        const auto orderStats = reorderTaskSlotsByteAware(
            graph, schedule, model, schedule.mtasks->tasks, schedule.compute, origComputeRank,
            [](const Graph& g, const Schedule& s, auto keep, auto add) {
                visitEdges(g, s, std::move(keep), std::move(add));
            },
            minDirectProb);
        if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
            std::fprintf(stderr,
                         "[mtask-dbg-mode-order] tasks=%zu reordered=%zu directNodes=%zu fullDirectBytes=%zu->%zu sigPairs=%zu->%zu\n",
                         orderStats.tasksProcessed, orderStats.tasksReordered, orderStats.directNodes,
                         orderStats.fullDirectBytesBefore, orderStats.fullDirectBytesAfter,
                         orderStats.sigGroupedPairsBefore, orderStats.sigGroupedPairsAfter);
        }
    }

    // P3C: Pin certified single-writer scalar sparse-commit anchor tasks to their owner lanes.
    if (usedHierarchical) {
        const auto sparsePlan = buildSparseCommitPlan(graph, schedule);
        applySparseCommitAnchors(schedule, sparsePlan);
        if (const auto* dbg = std::getenv("GRHSIM_MTASK_DEBUG"); dbg && dbg[0] == '1') {
            std::size_t totalNba = 0, pinnedAnchors = 0;
            for (const auto& st : schedule.states)
                if (!st.nba.empty()) ++totalNba;
            for (auto fw : sparsePlan.fixedWorkers)
                if (fw) ++pinnedAnchors;
            std::fprintf(stderr,
                         "[mtask-dbg-sparse-nba] enabled=%d eligible=%zu/%zu anchors=%zu scratch=%zuB dirty=%zuB fallback(multi=%zu,nonScalar=%zu,noAnchor=%zu)\n",
                         sparsePlan.enabled ? 1 : 0, sparsePlan.states.size(), totalNba, pinnedAnchors,
                         sparsePlan.totalScratchBytes, sparsePlan.totalDirtyBytes,
                         sparsePlan.fallbackMultiWriter, sparsePlan.fallbackNonScalar,
                         sparsePlan.fallbackNoAnchor);
        }
    }
}

std::optional<std::vector<std::uint32_t>> partitionHypergraphKm1(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::size_t numBlocks,
    double imbalance,
    std::size_t seed,
    std::size_t solverThreads,
    std::string& error) {
    return partitionHypergraphKm1Impl(
        numVertices, hyperedgeOffsets, pins, edgeWeights, vertexWeights,
        numBlocks, imbalance, seed, solverThreads, error);
}

void planMTasksIsland(
    const core::Graph& graph,
    const Schedule& schedule,
    std::span<const NodeId> islandNodes,
    std::uint32_t islandId,
    std::uint32_t physicalCcd,
    std::uint32_t lanesPerIsland,
    std::span<const std::uint32_t> multiExportComp,
    std::span<const std::uint8_t> hasExportWriter,
    std::span<const std::uint8_t> isExportedState,
    const guide::Model* model,
    std::vector<MTask>& outTasks,
    std::vector<NodeId>& outComputeOrder,
    const IslandGraphSlice* prebuiltSlice,
    std::uint64_t* outIslandLiveCP,
    std::size_t* outIslandDagEdges,
    std::span<const std::uint64_t> nodeExportCommitCost) {
    if (islandNodes.empty())
        return;
    const std::size_t B = std::max<std::size_t>(1, lanesPerIsland);
    const std::size_t K = islandNodes.size();
    const std::size_t numOrig = schedule.nodes.size();
    const bool hasGuide = model && model->sampleCount() > 0;

    std::vector<uint32_t> origComputeRank(numOrig, 0);
    for (std::size_t i = 0; i < schedule.compute.size(); ++i)
        if (schedule.compute[i] < numOrig)
            origComputeRank[schedule.compute[i]] = static_cast<uint32_t>(i);
    std::vector<uint32_t> origToLocal;
    if (!prebuiltSlice) {
        origToLocal.assign(numOrig, UINT32_MAX);
        for (std::size_t i = 0; i < K; ++i)
            origToLocal[islandNodes[i]] = static_cast<uint32_t>(i);
    }

    // Detect Top / Sparse / FastClock event classes within this island.
    std::unordered_map<uint32_t, std::size_t> detFanout;
    for (auto u : islandNodes) {
        if (!schedule.nodes[u].snEvent) continue;
        for (auto det : schedule.nodes[u].snEvent->detectors)
            ++detFanout[det.index];
    }

    struct IslCluster {
        std::vector<NodeId> members;
        std::vector<uint32_t> pred, succ;
        uint64_t cost = 0, liveCost = 0;
        uint64_t distTop = 0, distTail = 0;
        uint64_t liveTop = 0, liveTail = 0;
        std::size_t level = 0;
        uint32_t part = 0;
        uint8_t eventClass = EventClass::FastClock;
        bool isolatedTopCall = false;
        uint32_t exportComp = UINT32_MAX;
        uint8_t expWriter = 0;
        uint64_t commitCost = 0;
        uint32_t splitGroup = 0;
    };

    std::vector<IslCluster> nodes(K);
    uint64_t totalCost = 0, totalLive = 0, totalCommitCost = 0;
    const bool enableP2Balance = [] {
        if (const char* v = std::getenv("GRHSIM_P2_COMMIT_BALANCE"); v && v[0] != '\0')
            return std::string_view(v) != "0";
        return true;
    }();
    for (std::size_t i = 0; i < K; ++i) {
        const NodeId u = islandNodes[i];
        auto& cl = nodes[i];
        cl.members.push_back(u);
        if (schedule.nodes[u].snEvent) {
            const auto& ev = *schedule.nodes[u].snEvent;
            if (ev.kind == EventKind::Top) {
                cl.eventClass = EventClass::Top;
            } else {
                bool isSparse = false;
                for (auto det : ev.detectors)
                    if (detFanout[det.index] <= 64) { isSparse = true; break; }
                cl.eventClass = isSparse ? EventClass::Sparse : EventClass::FastClock;
            }
        }
        if (schedule.nodes[u].kind == NodeKind::Call && cl.eventClass == EventClass::Top) {
            for (auto op : schedule.nodes[u].members)
                if (graph.opKind(op) == dialect::grhsim::op::dpicCall) {
                    cl.isolatedTopCall = true;
                    break;
                }
        }
        cl.cost = computeNodeCost(graph, schedule.nodes[u]);
        if (hasGuide) {
            const auto rawOpt = model->calibratedNodeWeight(cl.cost, schedule.nodes[u].members);
            const uint64_t maxSane = std::max<uint64_t>(cl.cost * 8, 65536);
            cl.liveCost = std::clamp<uint64_t>(rawOpt, 1, maxSane);
        } else {
            cl.liveCost = cl.cost;
        }
        cl.exportComp = u < multiExportComp.size() ? multiExportComp[u] : UINT32_MAX;
        cl.expWriter = u < hasExportWriter.size() ? hasExportWriter[u] : 0u;
        cl.commitCost = (enableP2Balance && u < nodeExportCommitCost.size()) ? nodeExportCommitCost[u] : 0u;
        cl.splitGroup = schedule.nodes[u].splitGroup;
        totalCost += cl.cost;
        totalLive += cl.liveCost;
        totalCommitCost += cl.commitCost;
    }

    auto addEdge = [&](uint32_t u, uint32_t v) {
        if (u == UINT32_MAX || v == UINT32_MAX || u == v) return;
        nodes[u].succ.push_back(v);
    };

    // 1-3. Use prebuilt O(E+S+N) island-local CSR slice when supplied by planHierarchicalStateWorkers,
    //      otherwise construct island edges directly (preserves standalone planMTasksIsland callers).
    (void)isExportedState;
    if (prebuiltSlice) {
        for (const auto& [lu, lv] : prebuiltSlice->edges)
            addEdge(lu, lv);
    } else {
        // 1. Intra-island combinational boundaries (strictly verify 0 cross-island edges!).
        for (const auto& row : schedule.boundaries) {
            if (row.producer == noNode || row.producer >= numOrig) continue;
            const uint32_t lu = origToLocal[row.producer];
            if (lu == UINT32_MAX) continue;
            for (auto v : row.consumers) {
                if (v >= numOrig) continue;
                const uint32_t lv = origToLocal[v];
                if (lv == UINT32_MAX)
                    throw std::logic_error("Cross-island combinational boundary detected in planMTasksIsland");
                addEdge(lu, lv);
            }
        }
        // 2. Intra-island state dependencies (WAR + WAW within this island; 0 xIsland edges).
        for (std::size_t s = 0; s < schedule.states.size(); ++s) {
            const auto& st = schedule.states[s];
            if (requiresComputeWar(graph, schedule, s)) {
                for (auto r : st.readers) {
                    if (r >= numOrig || origToLocal[r] == UINT32_MAX) continue;
                    const uint32_t lr = origToLocal[r];
                    for (auto w : st.writers)
                        if (w < numOrig && origToLocal[w] != UINT32_MAX)
                            addEdge(lr, origToLocal[w]);
                }
            }
            uint32_t prevW = UINT32_MAX;
            for (auto w : st.writers) {
                if (w >= numOrig || origToLocal[w] == UINT32_MAX) continue;
                const uint32_t lw = origToLocal[w];
                if (prevW != UINT32_MAX) addEdge(prevW, lw);
                prevW = lw;
            }
        }
        // 3. Intra-island ordered external effects.
        std::unordered_map<core::OperationId, uint32_t, core::OperationIdHash> effectOwner;
        for (std::size_t i = 0; i < K; ++i) {
            for (auto op : schedule.nodes[islandNodes[i]].members)
                if (core::operationEffect(graph, op) == core::OpEffect::External)
                    effectOwner.emplace(op, static_cast<uint32_t>(i));
        }
        uint32_t prevEff = UINT32_MAX;
        for (auto op : orderedEffects(graph)) {
            const auto it = effectOwner.find(op);
            if (it == effectOwner.end() || relaxEffectOrder(graph, op, schedule.threadsDpi)) continue;
            if (prevEff != UINT32_MAX) addEdge(prevEff, it->second);
            prevEff = it->second;
        }
    }

    std::vector<uint32_t> order;
    auto rebuild = [&]() {
        std::vector<uint32_t> seen(nodes.size(), UINT32_MAX);
        for (uint32_t u = 0; u < nodes.size(); ++u) {
            nodes[u].pred.clear();
        }
        for (uint32_t u = 0; u < nodes.size(); ++u) {
            for (auto v : nodes[u].succ) {
                if (seen[v] != u)
                    nodes[v].pred.push_back(u);
                seen[v] = u;
            }
            nodes[u].succ.clear();
        }
        for (uint32_t v = 0; v < nodes.size(); ++v)
            for (auto u : nodes[v].pred)
                nodes[u].succ.push_back(v);

        std::vector<uint32_t> pending(nodes.size(), 0);
        order.clear();
        for (uint32_t u = 0; u < nodes.size(); ++u) {
            nodes[u].level = 0;
            pending[u] = static_cast<uint32_t>(nodes[u].pred.size());
            if (!nodes[u].members.empty() && pending[u] == 0)
                order.push_back(u);
        }
        for (std::size_t qi = 0; qi < order.size(); ++qi) {
            const uint32_t u = order[qi];
            for (auto v : nodes[u].succ) {
                nodes[v].level = std::max(nodes[v].level, nodes[u].level + 1);
                if (--pending[v] == 0) order.push_back(v);
            }
        }
        if (std::ranges::any_of(pending, [](uint32_t x) { return x != 0; }))
            throw std::invalid_argument("Cyclic intra-island MTask dependency graph");
        for (auto u : order) {
            uint64_t dt = 0, lt = 0;
            for (auto p : nodes[u].pred) {
                dt = std::max(dt, nodes[p].distTop + nodes[p].cost);
                lt = std::max(lt, nodes[p].liveTop + nodes[p].liveCost);
            }
            nodes[u].distTop = dt;
            nodes[u].liveTop = lt;
        }
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const uint32_t u = *it;
            uint64_t dt = 0, lt = 0;
            for (auto v : nodes[u].succ) {
                dt = std::max(dt, nodes[v].cost + nodes[v].distTail);
                lt = std::max(lt, nodes[v].liveCost + nodes[v].liveTail);
            }
            nodes[u].distTail = dt;
            nodes[u].liveTail = lt;
        }
    };

    rebuild();
    for (auto& nd : nodes) {
        const uint64_t extra = 64 * std::min<std::size_t>(8, nd.succ.size() / 8);
        nd.cost += extra;
        if (!hasGuide) nd.liveCost += extra;
        totalCost += extra;
    }
    rebuild();

    // Wave 11/12 (P11C-2 / P12C-2): Resolve stochastic scenario table & early-release split settings once.
    const char* islScenPath = std::getenv("GRHSIM_ISLAND_SCENARIOS");
    if (!islScenPath || islScenPath[0] == '\0')
        islScenPath = std::getenv("GRHSIM_ISLAND_TASK_TICKS");
    if (!islScenPath || islScenPath[0] == '\0')
        islScenPath = std::getenv("GRHSIM_WARMSTART_SCENARIOS");
    const bool hasIslScenFile = islScenPath && islScenPath[0] != '\0';
    const bool enableStochSched = [&]() {
        if (const char* v = std::getenv("GRHSIM_ISLAND_SCENARIO_SCHED"); v && v[0] != '\0')
            return std::string_view(v) != "0";
        return hasIslScenFile;
    }();
    const bool enableEarlyRelease = [&]() {
        if (const char* v = std::getenv("GRHSIM_EARLY_RELEASE_SPLIT"); v && v[0] != '\0')
            return std::string_view(v) != "0";
        return enableStochSched;
    }();
    const bool enableFatBucket = [&]() {
        if (const char* v = std::getenv("GRHSIM_W13_FAT_BUCKET"); v && v[0] != '\0')
            return std::string_view(v) != "0";
        return false;
    }();
    auto scenTblPtr = (enableStochSched && hasIslScenFile) ? loadIslandScenarioTable(islScenPath) : nullptr;

    // P12C-2: Save compact pre-coarsening supernode DAG snapshot for proven-acyclic early-release splitting
    // and supernode-granularity clamped scenario duration attribution (prevents pure_comb collapse & outlier spikes!).
    struct OrigSupernodeSnap {
        std::vector<uint64_t> cost, liveCost, commitCost;
        std::vector<uint8_t> eventClass, expWriter, isolatedTop;
        std::vector<std::vector<uint32_t>> succ, pred;
        std::unordered_map<NodeId, uint32_t> nodeToLocal;
        std::size_t nScen = 1;
        std::vector<double> scenProb;
        std::vector<uint8_t> scenWl;
        std::vector<float> origDur;     // [K * nScen], clamped per-supernode scenario ticks
        std::vector<double> origDurMean; // [K]
    };
    OrigSupernodeSnap origSnap;
    const bool needOrigDag = (enableEarlyRelease || enableFatBucket) && K >= 8;
    if ((enableEarlyRelease || enableFatBucket || enableStochSched) && B > 1 && K >= 4) {
        origSnap.cost.resize(K);
        origSnap.liveCost.resize(K);
        origSnap.commitCost.resize(K);
        origSnap.eventClass.resize(K);
        origSnap.expWriter.resize(K);
        origSnap.isolatedTop.resize(K);
        if (needOrigDag) {
            origSnap.succ.resize(K);
            origSnap.pred.resize(K);
        }
        origSnap.nodeToLocal.reserve(K * 2);
        for (uint32_t i = 0; i < K; ++i) {
            origSnap.cost[i] = nodes[i].cost;
            origSnap.liveCost[i] = nodes[i].liveCost;
            origSnap.commitCost[i] = nodes[i].commitCost;
            origSnap.eventClass[i] = nodes[i].eventClass;
            origSnap.expWriter[i] = nodes[i].expWriter;
            origSnap.isolatedTop[i] = nodes[i].isolatedTopCall ? 1u : 0u;
            if (needOrigDag) {
                origSnap.succ[i] = nodes[i].succ;
                origSnap.pred[i] = nodes[i].pred;
            }
            origSnap.nodeToLocal.emplace(islandNodes[i], i);
        }
        origSnap.nScen = (scenTblPtr && scenTblPtr->numScenarios > 0) ? scenTblPtr->numScenarios : 1u;
        origSnap.scenProb.assign(origSnap.nScen, 1.0);
        origSnap.scenWl.assign(origSnap.nScen, 0u);
        if (scenTblPtr && scenTblPtr->numScenarios > 0) {
            origSnap.scenProb = scenTblPtr->scenProb;
            origSnap.scenWl = scenTblPtr->scenWl;
        }
        const std::size_t nS = origSnap.nScen;
        origSnap.origDur.assign(K * nS, 0.0f);
        origSnap.origDurMean.assign(K, 0.0);
        if (scenTblPtr && scenTblPtr->numScenarios > 0 && !scenTblPtr->stateTicks.empty()) {
            std::vector<uint8_t> hasStateTick(K, 0u);
            std::vector<uint32_t> hitLocs;
            double sumMatchedRaw = 0.0;
            for (const auto& st : schedule.states) {
                if (!st.declaration || st.writers.empty()) continue;
                hitLocs.clear();
                for (NodeId w : st.writers)
                    if (const auto it = origSnap.nodeToLocal.find(w); it != origSnap.nodeToLocal.end())
                        hitLocs.push_back(it->second);
                if (hitLocs.empty()) continue;
                const auto sym = graph.symbolText(graph.operationSymbol(st.declaration));
                if (sym.empty()) continue;
                const auto tit = scenTblPtr->stateTicks.find(std::string(sym));
                if (tit == scenTblPtr->stateTicks.end() || tit->second.size() < nS) continue;
                const double invW = 1.0 / double(hitLocs.size());
                for (uint32_t li : hitLocs) {
                    hasStateTick[li] = 1u;
                    float* row = origSnap.origDur.data() + static_cast<std::size_t>(li) * nS;
                    for (std::size_t k = 0; k < nS; ++k) {
                        const double add = double(tit->second[k]) * invW;
                        row[k] += static_cast<float>(add);
                        sumMatchedRaw += origSnap.scenProb[k] * add;
                    }
                }
            }
            double totalW = 0.0;
            for (uint32_t i = 0; i < K; ++i)
                totalW += double(std::max<uint64_t>(1, hasGuide ? origSnap.liveCost[i] : origSnap.cost[i]));
            double meanIslSum = sumMatchedRaw;
            std::vector<double> scenScale(nS, 1.0);
            if (islandId < scenTblPtr->numIslands && scenTblPtr->scenIslSum.size() >= (islandId + 1) * nS) {
                double mSum = 0.0;
                for (std::size_t k = 0; k < nS; ++k)
                    mSum += origSnap.scenProb[k] * scenTblPtr->scenIslSum[islandId * nS + k];
                if (mSum > 1e-6) {
                    meanIslSum = mSum;
                    for (std::size_t k = 0; k < nS; ++k)
                        scenScale[k] = std::clamp(scenTblPtr->scenIslSum[islandId * nS + k] / mSum, 0.25, 4.0);
                }
            }
            const double tickPerW = (totalW > 1e-6 && meanIslSum > 1e-6) ? (meanIslSum / totalW) : 1.0;
            // Clamp state-attributed supernodes against [0.35, 3.0] * guideBase so pure_comb never
            // collapses inside mixed tasks AND single-state attribution outliers never distort the CP!
            for (uint32_t i = 0; i < K; ++i) {
                const double base = std::max(1.0, double(hasGuide ? origSnap.liveCost[i] : origSnap.cost[i]) * tickPerW);
                float* row = origSnap.origDur.data() + static_cast<std::size_t>(i) * nS;
                double meanAcc = 0.0;
                for (std::size_t k = 0; k < nS; ++k) {
                    const double g = base * scenScale[k];
                    const double d = hasStateTick[i]
                        ? std::clamp(double(row[k]), g * 0.35, g * 3.0)
                        : g;
                    row[k] = static_cast<float>(d);
                    meanAcc += origSnap.scenProb[k] * d;
                }
                origSnap.origDurMean[i] = meanAcc;
            }
        } else {
            for (uint32_t i = 0; i < K; ++i) {
                const double w = double(std::max<uint64_t>(1, hasGuide ? origSnap.liveCost[i] : origSnap.cost[i]));
                origSnap.origDur[i] = static_cast<float>(w);
                origSnap.origDurMean[i] = w;
            }
        }
    }
    // 4. Intra-CCD B-way core placement (Mt-KaHyPar KM1 on large islands, prefix on tiny islands).
    if (B > 1 && order.size() >= B) {
        bool placedKm1 = false;
        if (hasMtKaHyPar() && order.size() >= B * 8) {
            std::unordered_map<uint32_t, uint32_t> compAtom;
            std::vector<uint32_t> nodeAtom(K, 0);
            std::size_t numAtoms = 0;
            for (uint32_t i = 0; i < K; ++i) {
                if (nodes[i].exportComp != UINT32_MAX) {
                    auto [it, fresh] = compAtom.emplace(nodes[i].exportComp, static_cast<uint32_t>(numAtoms));
                    if (fresh) ++numAtoms;
                    nodeAtom[i] = it->second;
                } else {
                    nodeAtom[i] = static_cast<uint32_t>(numAtoms++);
                }
            }
            if (numAtoms >= B) {
                std::vector<uint64_t> aLive(numAtoms, 0), aStat(numAtoms, 0);
                uint64_t sumL = 0, sumS = 0;
                for (uint32_t i = 0; i < K; ++i) {
                    aLive[nodeAtom[i]] += nodes[i].liveCost;
                    aStat[nodeAtom[i]] += nodes[i].cost;
                    sumL += nodes[i].liveCost;
                    sumS += nodes[i].cost;
                }
                // P8C-1b: Preserve full calibrated live mass of indivisible multiExportComp atoms
                // (never clip to sumL/(B*2), which underpriced heavy fixed writer components!).
                const double sScale = (sumL > 0 && sumS > 0) ? (0.20 * double(sumL) / double(sumS)) : 0.0;
                std::vector<uint64_t> aRawW(numAtoms, 1);
                for (std::size_t a = 0; a < numAtoms; ++a)
                    aRawW[a] = std::max<uint64_t>(1, aLive[a] + static_cast<uint64_t>(std::llround(double(aStat[a]) * sScale)));
                const auto aVW = quantizePositiveWeights(aRawW, uint64_t{1} << 29);

                std::vector<std::size_t> offs{0};
                std::vector<uint32_t> pins;
                std::vector<int32_t> ews;
                std::vector<uint32_t> tmp;
                for (uint32_t u = 0; u < K; ++u) {
                    if (nodes[u].succ.empty()) continue;
                    tmp.clear();
                    tmp.push_back(nodeAtom[u]);
                    for (auto v : nodes[u].succ) tmp.push_back(nodeAtom[v]);
                    std::ranges::sort(tmp);
                    tmp.erase(std::unique(tmp.begin(), tmp.end()), tmp.end());
                    if (tmp.size() >= 2 && tmp.size() <= 256) {
                        pins.insert(pins.end(), tmp.begin(), tmp.end());
                        offs.push_back(pins.size());
                        ews.push_back(1);
                    }
                }
                std::string km1Err;
                if (auto partOpt = partitionHypergraphKm1Impl(
                        numAtoms, offs, pins, ews, aVW, B, /*imbalance=*/0.05, /*seed=*/islandId, /*threads=*/4, km1Err)) {
                    for (uint32_t i = 0; i < K; ++i)
                        nodes[i].part = (*partOpt)[nodeAtom[i]];
                    placedKm1 = true;
                }
            }
        }
        if (!placedKm1) {
            uint64_t prefix = 0;
            const uint64_t denom = std::max<uint64_t>(1, totalCost);
            std::unordered_map<uint32_t, uint32_t> compPart;
            for (auto u : order) {
                uint32_t p = static_cast<uint32_t>(std::min<uint64_t>(B - 1, prefix * B / denom));
                if (nodes[u].exportComp != UINT32_MAX) {
                    auto [it, fresh] = compPart.emplace(nodes[u].exportComp, p);
                    p = it->second;
                }
                nodes[u].part = p;
                prefix += nodes[u].cost;
            }
        }
        // Wave 13 Pillar 1: Spread siblings of the same splitGroup across distinct home lanes.
        std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> splitGrpLane;
        for (auto u : order) {
            const uint32_t sg = nodes[u].splitGroup;
            if (sg == 0) continue;
            auto [it, fresh] = splitGrpLane.emplace(sg, std::pair{nodes[u].part, 0u});
            if (!fresh) {
                ++it->second.second;
                nodes[u].part = static_cast<uint32_t>((it->second.first + it->second.second) % B);
            }
        }
    }

    // 5. Intra-island coarsening (P10C-2: depth-compressed CP-isolated coarsening gated behind
    // GRHSIM_P10_CP_SQUEEZE=1; default OFF after W10b ablation showed perCoreTarget=48 outperformed 32).
    const std::size_t numCcds = std::max<std::size_t>(1, schedule.cacheGroups);
    const bool enableP10CpSqueeze = [] {
        if (const char* v = std::getenv("GRHSIM_P10_CP_SQUEEZE"); v && v[0] != '\0')
            return std::string_view(v) != "0";
        return false;
    }();
    std::size_t perCoreTarget = numCcds <= 2 ? 64u : (numCcds <= 4 ? (enableP10CpSqueeze ? 44u : 52u) : (enableP10CpSqueeze ? 32u : 48u));
    if (const char* v = std::getenv("GRHSIM_ISLAND_TASKS_PER_CORE"); v && v[0] != '\0')
        perCoreTarget = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 8, 96);
    const std::size_t target = std::min<std::size_t>(order.size(), std::clamp<std::size_t>(perCoreTarget * B, 32, 640));
    const bool large = order.size() > 8 * target;
    const std::size_t buckets = std::clamp(order.size() / 12, std::max<std::size_t>(1, target / 2), target);
    const uint64_t cap = std::max<uint64_t>(1, totalCost / buckets);
    uint64_t rawCP = 0, rawLiveCP = 0;
    for (auto u : order) {
        rawCP = std::max(rawCP, nodes[u].distTop + nodes[u].cost + nodes[u].distTail);
        rawLiveCP = std::max(rawLiveCP, nodes[u].liveTop + nodes[u].liveCost + nodes[u].liveTail);
    }
    const uint64_t cpCap = large
        ? std::max<uint64_t>(rawCP * 9 / 8, (totalCost * 6) / std::max<uint64_t>(1, 5 * B))
        : UINT64_MAX / 4;
    const uint64_t liveCpCap = (large && hasGuide)
        ? std::max<uint64_t>(rawLiveCP * (enableP10CpSqueeze ? 17 : 18) / 16,
                             (totalLive * 6) / std::max<uint64_t>(1, 5 * B))
        : UINT64_MAX / 4;
    // P10C-2: Bound per-task live cost strictly to max(totalLive/(4B), rawLiveCP/6) instead of rawLiveCP,
    // preventing coarsening from bundling 3k-5k t/c of unrelated nodes into a single bloated CP task!
    const uint64_t liveTaskCap = hasGuide
        ? (enableP10CpSqueeze
               ? std::max<uint64_t>(totalLive / std::max<uint64_t>(1, 4 * B), rawLiveCP / 6)
               : std::max<uint64_t>(rawLiveCP, totalLive / std::max<uint64_t>(1, 4 * B)))
        : UINT64_MAX / 4;
    // P9C-2: Prevent coarsening from bundling > 1/(2B) of island Phase-2 export commit load
    // into a single non-multiExportComp MTask (so commitOwner spreads evenly across all B lanes!).
    const uint64_t commitTaskCap = (enableP2Balance && totalCommitCost > 0 && B > 1)
        ? std::max<uint64_t>(64, totalCommitCost / (2 * B))
        : UINT64_MAX / 4;
    const std::size_t maxSlotsTask = std::max<std::size_t>(
        256, (order.size() * 2) / std::max<std::size_t>(1, target));

    auto contractIsl = [&](uint64_t effCap, uint64_t effCpCap, uint64_t effLiveCpCap,
                           uint64_t effLiveTaskCap, std::size_t effMaxSlots, bool allowMixedExp, auto sweep,
                           std::size_t minCount = 0) {
        const std::size_t stopAt = minCount ? minCount : target;
        auto count = order.size();
        if (count <= stopAt) return;
        std::vector<uint32_t> owner(nodes.size());
        std::iota(owner.begin(), owner.end(), 0u);
        std::vector<std::size_t> slotCnt(nodes.size(), 0);
        for (auto u : order) slotCnt[u] = nodes[u].members.size();
        sweep([&](uint32_t u, uint32_t into) {
            const uint32_t r = owner[into];
            if (u == r || count <= stopAt) return false;
            if (nodes[u].isolatedTopCall || nodes[r].isolatedTopCall) return false;
            if (nodes[u].splitGroup != 0 || nodes[r].splitGroup != 0) return false;
            if (nodes[u].eventClass != nodes[r].eventClass) return false;
            if (!allowMixedExp && nodes[u].expWriter != nodes[r].expWriter) return false;
            if (nodes[u].exportComp != UINT32_MAX && nodes[r].exportComp != UINT32_MAX &&
                nodes[u].exportComp != nodes[r].exportComp)
                return false;
            const bool sameExpComp =
                nodes[u].exportComp != UINT32_MAX && nodes[u].exportComp == nodes[r].exportComp;
            const uint64_t ncm = nodes[u].commitCost + nodes[r].commitCost;
            if (!sameExpComp && nodes[u].commitCost > 0 && nodes[r].commitCost > 0 && ncm > commitTaskCap)
                return false;
            const std::size_t ns = slotCnt[u] + slotCnt[r];
            if (ns > effMaxSlots) return false;
            const bool exempt = (nodes[u].eventClass != EventClass::FastClock);
            const uint64_t nc = nodes[u].cost + nodes[r].cost;
            const uint64_t nt = std::max(nodes[u].distTop, nodes[r].distTop);
            const uint64_t nta = std::max(nodes[u].distTail, nodes[r].distTail);
            const uint64_t nl = nodes[u].liveCost + nodes[r].liveCost;
            const uint64_t nlt = std::max(nodes[u].liveTop, nodes[r].liveTop);
            const uint64_t nlta = std::max(nodes[u].liveTail, nodes[r].liveTail);
            if (nc > effCap || nl > effLiveTaskCap ||
                (!exempt && (nt + nc + nta > effCpCap || nlt + nl + nlta > effLiveCpCap)))
                return false;
            owner[u] = r;
            slotCnt[r] = ns;
            nodes[r].cost = nc;
            nodes[r].liveCost = nl;
            nodes[r].commitCost = ncm;
            nodes[r].distTop = nt;
            nodes[r].distTail = nta;
            nodes[r].liveTop = nlt;
            nodes[r].liveTail = nlta;
            if (nodes[u].exportComp != UINT32_MAX) nodes[r].exportComp = nodes[u].exportComp;
            nodes[r].expWriter = static_cast<uint8_t>(nodes[r].expWriter | nodes[u].expWriter);
            --count;
            return true;
        });
        if (count == order.size()) return;
        std::vector<IslCluster> next(nodes.size());
        for (auto u : order) {
            const uint32_t r = owner[u];
            auto& g = next[r];
            g.cost = nodes[r].cost;
            g.liveCost = nodes[r].liveCost;
            g.commitCost = nodes[r].commitCost;
            g.part = nodes[r].part;
            g.eventClass = nodes[r].eventClass;
            g.isolatedTopCall = g.isolatedTopCall || nodes[u].isolatedTopCall;
            g.exportComp = nodes[r].exportComp;
            g.expWriter = static_cast<uint8_t>(g.expWriter | nodes[u].expWriter);
            g.splitGroup = nodes[r].splitGroup ? nodes[r].splitGroup : nodes[u].splitGroup;
            g.members.insert(g.members.end(), nodes[u].members.begin(), nodes[u].members.end());
            for (auto v : nodes[u].succ)
                if (r != owner[v]) g.succ.push_back(owner[v]);
        }
        nodes.swap(next);
        rebuild();
    };

    if (order.size() > target) {
        for (bool forward : {false, true}) {
            contractIsl(cap, cpCap, liveCpCap, liveTaskCap, maxSlotsTask, /*allowMixedExp=*/false, [&](auto join) {
                for (std::size_t idx = 0; idx < order.size(); ++idx) {
                    const uint32_t u = order[forward ? idx : order.size() - 1 - idx];
                    const auto& nbrs = forward ? nodes[u].pred : nodes[u].succ;
                    if (nbrs.size() != 1) continue;
                    const uint32_t v = nbrs.front();
                    if (nodes[u].part == nodes[v].part) join(u, v);
                }
            });
        }
        contractIsl(cap, cpCap, liveCpCap, liveTaskCap, maxSlotsTask, /*allowMixedExp=*/false, [&](auto join) {
            using Sig = std::tuple<uint8_t, uint8_t, uint32_t, std::vector<uint32_t>, std::vector<uint32_t>>;
            std::unordered_map<Sig, uint32_t, slang::hash<Sig>> sibs;
            for (auto u : order) {
                auto [it, fresh] = sibs.try_emplace(
                    Sig{nodes[u].eventClass, nodes[u].expWriter, nodes[u].part, nodes[u].pred, nodes[u].succ}, u);
                if (!fresh && !join(u, it->second)) it->second = u;
            }
        });
        auto stitchIsl = [&](std::size_t parity, uint64_t sCap, uint64_t sCp, uint64_t sLiveCp,
                             uint64_t sLiveTask, bool mixExp) {
            contractIsl(sCap, sCp, sLiveCp, sLiveTask, maxSlotsTask, mixExp, [&](auto join) {
                for (auto v : order) {
                    if (nodes[v].level % 2 == parity) continue;
                    uint32_t par = UINT32_MAX;
                    for (auto u : nodes[v].pred) {
                        if (nodes[u].level + 1 != nodes[v].level) continue;
                        if (par == UINT32_MAX) { par = u; continue; }
                        if (nodes[par].part != nodes[v].part || nodes[u].part != nodes[v].part ||
                            nodes[par].succ.size() > 8 || nodes[u].succ.size() > 8) {
                            par = UINT32_MAX;
                            break;
                        }
                        if (std::pair{nodes[u].succ.size(), u} < std::pair{nodes[par].succ.size(), par})
                            par = u;
                    }
                    if (par != UINT32_MAX) join(v, par);
                }
            });
        };
        auto bucketIsl = [&](uint64_t bCap, std::size_t div, uint64_t bCp, uint64_t bLiveCp,
                             uint64_t bLiveTask, std::size_t bMaxSlots, bool mixExp) {
            contractIsl(bCap, bCp, bLiveCp, bLiveTask, bMaxSlots, mixExp, [&](auto join) {
                auto sorted = order;
                if (sorted.empty()) return;
                uint64_t curLiveCP = 0;
                for (auto u : sorted)
                    curLiveCP = std::max(curLiveCP, nodes[u].liveTop + nodes[u].liveCost + nodes[u].liveTail);
                // P10C-2: Isolate critical/near-critical nodes (within 12.5% of CP) from bulk high-slack
                // nodes during horizontal bucketing so bulk ops never stretch the island critical path!
                auto isCritNode = [&](uint32_t u) -> uint8_t {
                    if (!enableP10CpSqueeze || !hasGuide || curLiveCP == 0) return 0u;
                    const uint64_t path = nodes[u].liveTop + nodes[u].liveCost + nodes[u].liveTail;
                    return (path * 8 >= curLiveCP * 7) ? 1u : 0u;
                };
                const auto maxL = nodes[sorted.back()].level;
                std::vector<uint64_t> lvlCap(maxL + 1, 0);
                std::vector<uint64_t> lvlLiveCap(maxL + 1, 0);
                for (auto u : sorted) {
                    lvlCap[nodes[u].level] += nodes[u].cost;
                    lvlLiveCap[nodes[u].level] += nodes[u].liveCost;
                }
                for (auto& c : lvlCap) c = std::min(bCap, std::max<uint64_t>(64, c / std::max<std::size_t>(1, div)));
                for (auto& c : lvlLiveCap) c = std::min(bLiveTask, std::max<uint64_t>(64, c / std::max<std::size_t>(1, div)));
                std::ranges::sort(sorted, {}, [&](uint32_t u) {
                    return std::tuple{nodes[u].level, nodes[u].eventClass, mixExp ? uint8_t{0} : nodes[u].expWriter,
                                      isCritNode(u), nodes[u].part, u};
                });
                uint32_t bucket = UINT32_MAX;
                uint64_t bCost = 0, bLive = 0;
                for (auto u : sorted) {
                    const uint64_t eCap = lvlCap[nodes[u].level];
                    const uint64_t eLiveCap = hasGuide ? lvlLiveCap[nodes[u].level] : UINT64_MAX / 4;
                    if (bucket == UINT32_MAX || nodes[bucket].level != nodes[u].level ||
                        nodes[bucket].eventClass != nodes[u].eventClass ||
                        (!mixExp && nodes[bucket].expWriter != nodes[u].expWriter) ||
                        isCritNode(bucket) != isCritNode(u) ||
                        nodes[bucket].part != nodes[u].part ||
                        bCost + nodes[u].cost > eCap ||
                        bLive + nodes[u].liveCost > eLiveCap ||
                        !join(u, bucket)) {
                        bucket = u;
                        bCost = nodes[u].cost;
                        bLive = nodes[u].liveCost;
                    } else {
                        bCost += nodes[u].cost;
                        bLive += nodes[u].liveCost;
                    }
                }
            });
        };
        auto contractDeg1Isl = [&](uint64_t dCap, uint64_t dCp, uint64_t dLiveCp, uint64_t dLiveTask,
                                   bool ignorePart, std::size_t minCnt) {
            for (bool forward : {false, true}) {
                contractIsl(dCap, dCp, dLiveCp, dLiveTask, maxSlotsTask * 2, /*allowMixedExp=*/false, [&](auto join) {
                    for (std::size_t idx = 0; idx < order.size(); ++idx) {
                        const uint32_t u = order[forward ? idx : order.size() - 1 - idx];
                        const auto& nbrs = forward ? nodes[u].pred : nodes[u].succ;
                        if (nbrs.size() != 1) continue;
                        const uint32_t v = nbrs.front();
                        if (ignorePart || nodes[u].part == nodes[v].part) join(u, v);
                    }
                }, minCnt);
            }
        };
        // P10C-2: Guaranteed-acyclic critical-chain vertical depth compression (level(par)+1 == level(v)
        // AND (par.succ.size() == 1 || v.pred.size() == 1) -> ZERO cycle risk, cuts deep chains!).
        auto depthCompressIsl = [&](uint64_t dCap, uint64_t dCp, uint64_t dLiveCp, uint64_t dLiveTask,
                                    std::size_t minCnt) {
            for (int iter = 0; iter < 2; ++iter) {
                for (std::size_t parity : {0u, 1u}) {
                    contractIsl(dCap, dCp, dLiveCp, dLiveTask, maxSlotsTask * 2, /*allowMixedExp=*/false, [&](auto join) {
                        for (auto v : order) {
                            if (nodes[v].level % 2 == parity) continue;
                            uint32_t bestPar = UINT32_MAX;
                            uint64_t bestTop = 0;
                            for (auto u : nodes[v].pred) {
                                if (nodes[u].level + 1 != nodes[v].level) continue;
                                if (nodes[u].succ.size() != 1 && nodes[v].pred.size() != 1) continue;
                                const uint64_t t = nodes[u].liveTop + nodes[u].liveCost;
                                if (bestPar == UINT32_MAX || t > bestTop) {
                                    bestPar = u;
                                    bestTop = t;
                                }
                            }
                            if (bestPar != UINT32_MAX) join(v, bestPar);
                        }
                    }, minCnt);
                }
            }
        };
        stitchIsl(0, cap, cpCap, liveCpCap, liveTaskCap, false);
        stitchIsl(1, cap, cpCap, liveCpCap, liveTaskCap, false);
        bucketIsl(cap, 2 * B, cpCap, liveCpCap, liveTaskCap, maxSlotsTask, false);
        stitchIsl(0, cap, cpCap, liveCpCap, liveTaskCap, false);
        if (enableP10CpSqueeze)
            contractDeg1Isl(cap, cpCap, liveCpCap, liveTaskCap, /*ignorePart=*/false, target);
        if (order.size() > target) {
            const uint64_t cap2 = std::max(cap, totalCost / std::max<std::size_t>(1, target / 2));
            const uint64_t liveCap2 = hasGuide
                ? std::max<uint64_t>(liveTaskCap, totalLive / std::max<std::size_t>(1, 3 * B))
                : UINT64_MAX / 4;
            bucketIsl(cap2, B, cpCap, liveCpCap, liveCap2, maxSlotsTask, false);
            stitchIsl(1, cap2, cpCap, liveCpCap, liveCap2, false);
            stitchIsl(0, cap2, cpCap, liveCpCap, liveCap2, false);
            if (enableP10CpSqueeze)
                contractDeg1Isl(cap2, cpCap, liveCpCap, liveCap2, /*ignorePart=*/true, target);
        }
        if (order.size() > target + target / 8) {
            const uint64_t cap3 = std::max(cap * 2, totalCost / std::max<std::size_t>(1, target / 2));
            const uint64_t cp3 = (cpCap < UINT64_MAX / 8)
                ? std::max<uint64_t>(rawCP * 5 / 4, (totalCost * 13) / std::max<uint64_t>(1, 10 * B))
                : cpCap;
            const uint64_t liveCp3 = (liveCpCap < UINT64_MAX / 8)
                ? std::max<uint64_t>(rawLiveCP * 5 / 4, (totalLive * 13) / std::max<uint64_t>(1, 10 * B))
                : liveCpCap;
            const uint64_t liveCap3 = hasGuide
                ? std::max<uint64_t>(liveTaskCap * 3 / 2, totalLive / std::max<std::size_t>(1, 2 * B))
                : UINT64_MAX / 4;
            bucketIsl(cap3, std::max<std::size_t>(1, B / 2), cp3, liveCp3, liveCap3, maxSlotsTask * 2, false);
            if (order.size() > target + target / 4) {
                stitchIsl(1, cap3, cp3, liveCp3, liveCap3, false);
                stitchIsl(0, cap3, cp3, liveCp3, liveCap3, false);
            }
        }
        // P10C-2: Final vertical depth-compression pass (runs even below target down to B*16 so
        // deep sequential chains like I4 maxD=31 collapse cleanly with ZERO CP stretch!).
        if (enableP10CpSqueeze && order.size() > B * 16) {
            const std::size_t minCnt = std::max<std::size_t>(B * 16, target / 2);
            const uint64_t capDeg = std::max(cap * 2, totalCost / std::max<std::size_t>(1, target / 2));
            const uint64_t liveDeg = hasGuide
                ? std::max<uint64_t>(liveTaskCap, totalLive / std::max<std::size_t>(1, 3 * B))
                : UINT64_MAX / 4;
            contractDeg1Isl(capDeg, cpCap, liveCpCap, liveDeg, /*ignorePart=*/true, minCnt);
            depthCompressIsl(capDeg, cpCap, liveCpCap, liveDeg, minCnt);
            contractDeg1Isl(capDeg, cpCap, liveCpCap, liveDeg, /*ignorePart=*/true, minCnt);
        }
    }

    // Wave 12/13 (P12C-2 / GRHSIM_W13_FAT_BUCKET): Astra §4.2 & §6.4 Proven-Acyclic Early-Release
    // Critical-Producer Splitting + Horizontal T4 Fat-Bucket Unbundling.
    if ((enableEarlyRelease || enableFatBucket) && B > 1 && order.size() >= 8 && origSnap.succ.size() == K) {
        const std::size_t nScenER = origSnap.nScen;
        const auto& erProb = origSnap.scenProb;
        const auto& origDurMean = origSnap.origDurMean;

        // Map each original supernode i in [0, K) to its current cluster id in nodes.
        std::vector<uint32_t> clusterOfOrig(K, UINT32_MAX);
        std::vector<double> clDur(nodes.size() * nScenER, 0.0);
        for (uint32_t cid : order) {
            double* dst = clDur.data() + static_cast<std::size_t>(cid) * nScenER;
            for (NodeId m : nodes[cid].members) {
                if (const auto it = origSnap.nodeToLocal.find(m); it != origSnap.nodeToLocal.end()) {
                    const uint32_t li = it->second;
                    clusterOfOrig[li] = cid;
                    const float* src = origSnap.origDur.data() + static_cast<std::size_t>(li) * nScenER;
                    for (std::size_t k = 0; k < nScenER; ++k) dst[k] += double(src[k]);
                }
            }
        }

        const double erXLanePen = 120.0;
        std::vector<double> clFT(nodes.size() * nScenER, 0.0);
        for (uint32_t u : order) {
            double* ftU = clFT.data() + static_cast<std::size_t>(u) * nScenER;
            const double* dU = clDur.data() + static_cast<std::size_t>(u) * nScenER;
            std::fill(ftU, ftU + nScenER, 0.0);
            for (uint32_t p : nodes[u].pred) {
                const double* ftP = clFT.data() + static_cast<std::size_t>(p) * nScenER;
                const double pen = (nodes[p].part != nodes[u].part) ? erXLanePen : 0.0;
                for (std::size_t k = 0; k < nScenER; ++k) {
                    const double cand = ftP[k] + pen;
                    if (cand > ftU[k]) ftU[k] = cand;
                }
            }
            for (std::size_t k = 0; k < nScenER; ++k) ftU[k] += dU[k];
        }

        // Backtrack critical paths across scenarios to rank blocking edges & critical clusters.
        std::unordered_map<uint64_t, double> critEdgeScore;
        std::vector<double> critClScore(nodes.size(), 0.0);
        for (std::size_t k = 0; k < nScenER; ++k) {
            double bestEnd = -1.0;
            uint32_t cur = UINT32_MAX;
            for (uint32_t u : order) {
                const double v = clFT[static_cast<std::size_t>(u) * nScenER + k];
                if (v > bestEnd) { bestEnd = v; cur = u; }
            }
            for (std::size_t hops = 0; hops < order.size() && cur != UINT32_MAX; ++hops) {
                critClScore[cur] += erProb[k];
                const double stCur = clFT[static_cast<std::size_t>(cur) * nScenER + k] -
                                     clDur[static_cast<std::size_t>(cur) * nScenER + k];
                if (stCur <= 1e-6) break;
                uint32_t bestP = UINT32_MAX;
                double bestDiff = 1e30;
                for (uint32_t p : nodes[cur].pred) {
                    const double pen = (nodes[p].part != nodes[cur].part) ? erXLanePen : 0.0;
                    const double diff = std::abs(clFT[static_cast<std::size_t>(p) * nScenER + k] + pen - stCur);
                    if (diff < bestDiff) { bestDiff = diff; bestP = p; }
                }
                if (bestP == UINT32_MAX || bestDiff > 1e-3) break;
                if (nodes[bestP].members.size() >= 4 && nodes[bestP].exportComp == UINT32_MAX &&
                    nodes[bestP].splitGroup == 0 && !nodes[bestP].isolatedTopCall) {
                    const uint64_t key = (uint64_t{bestP} << 32) | uint64_t{cur};
                    critEdgeScore[key] += erProb[k];
                }
                cur = bestP;
            }
        }

        std::vector<std::pair<double, uint64_t>> rankedEdges;
        rankedEdges.reserve(critEdgeScore.size());
        for (const auto& [ek, sc] : critEdgeScore) rankedEdges.emplace_back(sc, ek);
        std::ranges::stable_sort(rankedEdges, std::greater{}, [](const auto& kv) { return kv.first; });

        std::size_t maxSplits = 16;
        if (const char* v = std::getenv("GRHSIM_EARLY_RELEASE_MAX_SPLITS"); v && v[0] != '\0')
            maxSplits = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 0, 64);

        const std::size_t prevOrderSize = order.size();
        std::vector<uint8_t> splitDone(nodes.size(), 0u);
        std::vector<uint8_t> inA(K, 0u);
        std::vector<uint32_t> bfsQ;
        std::size_t splits = 0, fatSplits = 0, fatIndep = 0, fatPrefix = 0;
        double estSaved = 0.0;

        if (enableEarlyRelease) {
            for (const auto& [sc, ek] : rankedEdges) {
                (void)sc;
                if (splits >= maxSplits) break;
                const uint32_t u = static_cast<uint32_t>(ek >> 32);
                const uint32_t v = static_cast<uint32_t>(ek & 0xffffffffu);
                if (u >= splitDone.size() || splitDone[u] || v >= nodes.size()) continue;
                if (nodes[u].members.size() < 4 || nodes[u].exportComp != UINT32_MAX || nodes[u].splitGroup != 0)
                    continue;

                bfsQ.clear();
                for (NodeId m : nodes[u].members)
                    inA[origSnap.nodeToLocal.at(m)] = 0u;
                for (NodeId m : nodes[u].members) {
                    const uint32_t li = origSnap.nodeToLocal.at(m);
                    for (uint32_t w : origSnap.succ[li]) {
                        if (clusterOfOrig[w] == v) {
                            if (!inA[li]) { inA[li] = 1u; bfsQ.push_back(li); }
                            break;
                        }
                    }
                }
                for (std::size_t qh = 0; qh < bfsQ.size(); ++qh) {
                    const uint32_t cur = bfsQ[qh];
                    for (uint32_t p : origSnap.pred[cur]) {
                        if (clusterOfOrig[p] == u && !inA[p]) {
                            inA[p] = 1u;
                            bfsQ.push_back(p);
                        }
                    }
                }
                std::vector<NodeId> memA, memB;
                double durB = 0.0;
                uint64_t liveA = 0, liveB = 0, costA = 0, costB = 0, comA = 0, comB = 0;
                uint8_t expA = 0, expB = 0;
                for (NodeId m : nodes[u].members) {
                    const uint32_t li = origSnap.nodeToLocal.at(m);
                    if (inA[li]) {
                        memA.push_back(m);
                        liveA += origSnap.liveCost[li];
                        costA += origSnap.cost[li];
                        comA += origSnap.commitCost[li];
                        expA = static_cast<uint8_t>(expA | origSnap.expWriter[li]);
                    } else {
                        memB.push_back(m);
                        durB += origDurMean[li];
                        liveB += origSnap.liveCost[li];
                        costB += origSnap.cost[li];
                        comB += origSnap.commitCost[li];
                        expB = static_cast<uint8_t>(expB | origSnap.expWriter[li]);
                    }
                }
                if (memA.empty() || memB.empty()) continue;
                const uint64_t liveTot = liveA + liveB;
                if (liveTot == 0 || liveB * 4 < liveTot || liveA * 4 > liveTot * 3) continue;
                if (durB < 2.0 * erXLanePen) continue;

                const uint32_t newId = static_cast<uint32_t>(nodes.size());
                const uint32_t oldPart = nodes[u].part;
                const uint32_t dstPart = nodes[v].part;
                const uint8_t evCls = nodes[u].eventClass;
                nodes[u].members = std::move(memA);
                nodes[u].cost = costA;
                nodes[u].liveCost = liveA;
                nodes[u].commitCost = comA;
                nodes[u].expWriter = expA;
                nodes[u].part = dstPart;

                IslCluster clB;
                clB.members = std::move(memB);
                clB.cost = costB;
                clB.liveCost = liveB;
                clB.commitCost = comB;
                clB.eventClass = evCls;
                clB.exportComp = UINT32_MAX;
                clB.expWriter = expB;
                clB.part = oldPart;
                for (NodeId m : clB.members)
                    clusterOfOrig[origSnap.nodeToLocal.at(m)] = newId;
                nodes.push_back(std::move(clB));
                splitDone[u] = 1u;
                ++splits;
                estSaved += durB;
            }
        }

        // Wave 13 (GRHSIM_W13_FAT_BUCKET=1): Horizontal T4 Fat-Bucket Unbundling on CP/heavy clusters.
        // Prefers independent connected components inside the bucket (0 internal edges -> 100% parallel!),
        // falling back to a balanced backward-closed topological prefix when fully connected.
        if (enableFatBucket) {
            double totalClDur = 0.0;
            std::vector<double> clMeanDur(splitDone.size(), 0.0);
            for (uint32_t u : order) {
                double d = 0.0;
                for (std::size_t k = 0; k < nScenER; ++k)
                    d += erProb[k] * clDur[static_cast<std::size_t>(u) * nScenER + k];
                clMeanDur[u] = d;
                totalClDur += d;
            }
            const double meanClDur = order.empty() ? 0.0 : (totalClDur / double(order.size()));
            const double fatThresh = std::max(480.0, meanClDur * 1.5);
            std::vector<std::pair<double, uint32_t>> fatCands;
            for (uint32_t u : order) {
                if (u >= splitDone.size() || splitDone[u]) continue;
                if (nodes[u].members.size() < 4 || nodes[u].exportComp != UINT32_MAX ||
                    nodes[u].splitGroup != 0 || nodes[u].isolatedTopCall)
                    continue;
                if (clMeanDur[u] < fatThresh) continue;
                const double boost = critClScore[u] > 1e-4 ? (1.5 + critClScore[u]) : 1.0;
                fatCands.emplace_back(boost * clMeanDur[u], u);
            }
            std::ranges::stable_sort(fatCands, std::greater{}, [](const auto& kv) { return kv.first; });
            constexpr std::size_t kMaxFatSplits = 12;
            for (const auto& [score, u] : fatCands) {
                (void)score;
                if (fatSplits >= kMaxFatSplits) break;
                const auto& mems = nodes[u].members;
                // Find undirected connected components inside u.
                for (NodeId m : mems) inA[origSnap.nodeToLocal.at(m)] = 0u;
                std::vector<std::pair<double, std::vector<uint32_t>>> comps;
                for (NodeId m : mems) {
                    const uint32_t rootLi = origSnap.nodeToLocal.at(m);
                    if (inA[rootLi]) continue;
                    std::vector<uint32_t> comp;
                    bfsQ.clear();
                    inA[rootLi] = 1u;
                    bfsQ.push_back(rootLi);
                    double cDur = 0.0;
                    for (std::size_t qh = 0; qh < bfsQ.size(); ++qh) {
                        const uint32_t cur = bfsQ[qh];
                        comp.push_back(cur);
                        cDur += origDurMean[cur];
                        for (uint32_t w : origSnap.succ[cur])
                            if (clusterOfOrig[w] == u && !inA[w]) { inA[w] = 1u; bfsQ.push_back(w); }
                        for (uint32_t p : origSnap.pred[cur])
                            if (clusterOfOrig[p] == u && !inA[p]) { inA[p] = 1u; bfsQ.push_back(p); }
                    }
                    comps.emplace_back(cDur, std::move(comp));
                }
                for (NodeId m : mems) inA[origSnap.nodeToLocal.at(m)] = 0u;
                bool usedIndep = false;
                if (comps.size() >= 2) {
                    // Greedy LPT 2-way partition of independent components -> 0 internal A->B edges!
                    std::ranges::stable_sort(comps, std::greater{}, [](const auto& kv) { return kv.first; });
                    double wA = 0.0, wB = 0.0;
                    for (const auto& [cDur, comp] : comps) {
                        if (wA <= wB) {
                            wA += cDur;
                            for (uint32_t li : comp) inA[li] = 1u;
                        } else {
                            wB += cDur;
                        }
                    }
                    usedIndep = true;
                } else {
                    // Single connected component: backward-closed prefix in origComputeRank topological order.
                    std::vector<NodeId> topoMems = mems;
                    std::ranges::sort(topoMems, {}, [&](NodeId m) { return origComputeRank[m]; });
                    double wTot = 0.0;
                    for (NodeId m : topoMems) wTot += origDurMean[origSnap.nodeToLocal.at(m)];
                    double wAcc = 0.0;
                    for (NodeId m : topoMems) {
                        const uint32_t li = origSnap.nodeToLocal.at(m);
                        inA[li] = 1u;
                        wAcc += origDurMean[li];
                        if (wAcc >= 0.45 * wTot) break;
                    }
                    // Ensure strict backward closure inside u.
                    bfsQ.clear();
                    for (NodeId m : topoMems) {
                        const uint32_t li = origSnap.nodeToLocal.at(m);
                        if (inA[li]) bfsQ.push_back(li);
                    }
                    for (std::size_t qh = 0; qh < bfsQ.size(); ++qh) {
                        for (uint32_t p : origSnap.pred[bfsQ[qh]]) {
                            if (clusterOfOrig[p] == u && !inA[p]) { inA[p] = 1u; bfsQ.push_back(p); }
                        }
                    }
                }
                std::vector<NodeId> memA, memB;
                double durA = 0.0, durB = 0.0;
                uint64_t liveA = 0, liveB = 0, costA = 0, costB = 0, comA = 0, comB = 0;
                uint8_t expA = 0, expB = 0;
                for (NodeId m : mems) {
                    const uint32_t li = origSnap.nodeToLocal.at(m);
                    if (inA[li]) {
                        memA.push_back(m);
                        durA += origDurMean[li];
                        liveA += origSnap.liveCost[li];
                        costA += origSnap.cost[li];
                        comA += origSnap.commitCost[li];
                        expA = static_cast<uint8_t>(expA | origSnap.expWriter[li]);
                    } else {
                        memB.push_back(m);
                        durB += origDurMean[li];
                        liveB += origSnap.liveCost[li];
                        costB += origSnap.cost[li];
                        comB += origSnap.commitCost[li];
                        expB = static_cast<uint8_t>(expB | origSnap.expWriter[li]);
                    }
                }
                const uint64_t liveTot = liveA + liveB;
                if (memA.empty() || memB.empty() || liveTot == 0) continue;
                if (liveA * 4 < liveTot || liveB * 4 < liveTot) continue;
                if (durA < 2.0 * erXLanePen || durB < 2.0 * erXLanePen) continue;

                const uint32_t newId = static_cast<uint32_t>(nodes.size());
                const uint32_t oldPart = nodes[u].part;
                const uint8_t evCls = nodes[u].eventClass;
                nodes[u].members = std::move(memA);
                nodes[u].cost = costA;
                nodes[u].liveCost = liveA;
                nodes[u].commitCost = comA;
                nodes[u].expWriter = expA;

                IslCluster clB;
                clB.members = std::move(memB);
                clB.cost = costB;
                clB.liveCost = liveB;
                clB.commitCost = comB;
                clB.eventClass = evCls;
                clB.exportComp = UINT32_MAX;
                clB.expWriter = expB;
                clB.part = static_cast<uint32_t>((oldPart + 1u) % B);
                for (NodeId m : clB.members)
                    clusterOfOrig[origSnap.nodeToLocal.at(m)] = newId;
                nodes.push_back(std::move(clB));
                splitDone[u] = 1u;
                ++splits;
                ++fatSplits;
                if (usedIndep) ++fatIndep; else ++fatPrefix;
            }
        }

        if (splits > 0) {
            for (auto& nd : nodes) nd.succ.clear();
            for (uint32_t i = 0; i < K; ++i) {
                const uint32_t cu = clusterOfOrig[i];
                for (uint32_t j : origSnap.succ[i]) {
                    const uint32_t cv = clusterOfOrig[j];
                    if (cu != cv) nodes[cu].succ.push_back(cv);
                }
            }
            rebuild();
            if (order.size() != prevOrderSize + splits)
                throw std::logic_error("Early-release/fat-bucket split violated cluster acyclicity invariant");
            if (std::getenv("GRHSIM_MTASK_DEBUG") && std::getenv("GRHSIM_MTASK_DEBUG")[0] == '1') {
                std::fprintf(stderr,
                             "  [isl %u early-release] er=%zu fat=%zu(indep=%zu,pfx=%zu) tasks=%zu->%zu estSaved=%.0f\n",
                             islandId, splits - fatSplits, fatSplits, fatIndep, fatPrefix,
                             prevOrderSize, order.size(), estSaved);
            }
        }
    }

    uint64_t finLiveCP = 0;
    std::size_t finDagEdges = 0;
    for (auto u : order) {
        finLiveCP = std::max(finLiveCP, nodes[u].liveTop + nodes[u].liveCost + nodes[u].liveTail);
        finDagEdges += nodes[u].succ.size();
    }
    if (outIslandLiveCP) *outIslandLiveCP = finLiveCP;
    if (outIslandDagEdges) *outIslandDagEdges = finDagEdges;
    if (std::getenv("GRHSIM_MTASK_DEBUG") && std::getenv("GRHSIM_MTASK_DEBUG")[0] == '1') {
        const double avgCore = B ? double(totalLive) / double(B) : 1.0;
        const std::size_t finMaxD = order.empty() ? 0 : (nodes[order.back()].level + 1);
        std::fprintf(stderr, "  [isl %u pccd=%u] supernodes=%zu -> tasks=%zu edges=%zu maxD=%zu liveCP/avgCore=%.2fx\n",
                     islandId, physicalCcd, K, order.size(), finDagEdges, finMaxD,
                     avgCore > 0 ? double(finLiveCP) / avgCore : 0.0);
    }

    // 6. Intra-island 1xB locality-aware list scheduling (P8C-1b: runtime-aligned 120t/80t penalty!).
    const std::size_t M = order.size();
    std::vector<uint64_t> bottom(nodes.size(), 0);
    std::vector<uint32_t> remaining(nodes.size(), 0);
    auto weightOf = [&](uint32_t u) -> uint64_t {
        return hasGuide ? nodes[u].liveCost : nodes[u].cost;
    };
    uint64_t totalSchedW = 0;
    for (auto u : order) totalSchedW += weightOf(u);
    const uint64_t meanTaskW = M ? (totalSchedW / M) : 1;
    // Align with runtime CcdLocalPlan::scheduleLocal() transfer/wait penalty (~120t) when calibrated,
    // scaled gently when using uncalibrated static cost units.
    const uint64_t xLanePen = (hasGuide && model->hasSiliconCalibration())
        ? uint64_t{120}
        : std::clamp<uint64_t>(meanTaskW / 5, 120u, 800u);
    const uint64_t homeAffBonus = std::max<uint64_t>(40u, xLanePen / 3);

    using ReadyItem = std::pair<uint64_t, uint32_t>;
    std::priority_queue<ReadyItem> ready;
    uint64_t maxBottom = 0;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const uint32_t u = *it;
        uint64_t mx = 0;
        for (auto v : nodes[u].succ)
            mx = std::max(mx, bottom[v] + (nodes[u].part != nodes[v].part ? xLanePen : 0u));
        bottom[u] = weightOf(u) + mx;
        maxBottom = std::max(maxBottom, bottom[u]);
        remaining[u] = static_cast<uint32_t>(nodes[u].pred.size());
        if (remaining[u] == 0) ready.emplace(bottom[u], u);
    }

    const std::size_t bitWords = (M + 63) / 64;
    std::vector<uint64_t> strictAnc(M * bitWords, 0);
    std::vector<uint64_t> baseAnc(bitWords, 0);
    std::vector<uint32_t> lastTaskOnLane(B, UINT32_MAX);
    std::vector<uint32_t> laneStep(B, 0);
    std::vector<uint64_t> available(B, 0), laneWork(B, 0), finishTime(nodes.size(), 0);
    std::vector<uint32_t> assignedLocalIdx(nodes.size(), UINT32_MAX);
    std::vector<uint32_t> assignedLane(nodes.size(), 0);
    std::vector<uint32_t> taskCluster;
    taskCluster.reserve(M);
    std::unordered_map<uint32_t, uint32_t> compToLane;
    std::unordered_map<uint32_t, uint32_t> compTaskCount;
    std::unordered_map<uint32_t, uint64_t> compTotalWork;
    std::unordered_map<uint32_t, uint64_t> compTotalCommit;
    for (auto u : order) {
        if (nodes[u].exportComp != UINT32_MAX) {
            ++compTaskCount[nodes[u].exportComp];
            compTotalWork[nodes[u].exportComp] += weightOf(u);
            compTotalCommit[nodes[u].exportComp] += nodes[u].commitCost;
        }
    }
    std::vector<uint64_t> lanePendingComp(B, 0);
    std::vector<uint64_t> laneCommitWork(B, 0);
    // P9C-2: Calibrate Phase-2 commit-owner balance penalty to ~10% of avgLaneP1 so
    // heavy ExportScalar/ExportArray owners spread evenly across all B lanes without
    // hurting Phase-1 critical path.
    const double avgLaneP1 = B ? (double(totalSchedW) / double(B)) : 1.0;
    const double avgLaneCommit = B ? (double(totalCommitCost) / double(B)) : 0.0;
    const double commitScale = (enableP2Balance && avgLaneCommit > 1.0)
        ? (0.10 * avgLaneP1 / avgLaneCommit)
        : 0.0;
    const uint32_t baseTaskId = static_cast<uint32_t>(outTasks.size());
    const std::size_t baseComputeBegin = outComputeOrder.size();

    auto pickBestLane = [&](uint32_t u) -> uint32_t {
        const uint32_t homeL = static_cast<uint32_t>(nodes[u].part % B);
        const uint64_t uCommit = nodes[u].commitCost;
        const bool isCrit = enableP10CpSqueeze && maxBottom > 0 && (bottom[u] * 8 >= maxBottom * 7);
        const uint64_t effXLane = isCrit ? (xLanePen * 3 / 2) : xLanePen;
        const uint64_t effAff = isCrit ? (homeAffBonus / 2) : homeAffBonus;
        uint32_t bestL = homeL;
        uint64_t bestScore = UINT64_MAX;
        uint64_t bestProjWork = UINT64_MAX;
        for (uint32_t l = 0; l < B; ++l) {
            uint64_t st = available[l];
            for (auto p : nodes[u].pred)
                st = std::max(st, finishTime[p] + (assignedLane[p] != l ? effXLane : 0u));
            const uint64_t projWork = laneWork[l] + lanePendingComp[l];
            uint64_t commitPen = 0;
            if (uCommit > 0 && commitScale > 0.0) {
                // Weight penalty gently by task's commit share so big commit tasks spread strongly.
                const double share = std::clamp(double(uCommit) / std::max(1.0, 0.08 * avgLaneCommit), 0.25, 1.5);
                commitPen = static_cast<uint64_t>(std::llround(double(laneCommitWork[l] + uCommit) * commitScale * share));
                if (isCrit) commitPen /= 2;
            }
            const uint64_t sc = st + (l == homeL ? 0u : effAff) + (lanePendingComp[l] / 4) + commitPen;
            if (sc < bestScore || (sc == bestScore && projWork < bestProjWork)) {
                bestScore = sc;
                bestProjWork = projWork;
                bestL = l;
            }
        }
        return bestL;
    };

    auto pickBestCompLane = [&](uint32_t u, uint64_t compW, uint64_t compC) -> uint32_t {
        const uint32_t homeL = static_cast<uint32_t>(nodes[u].part % B);
        uint32_t bestL = homeL;
        uint64_t bestScore = UINT64_MAX;
        uint64_t bestProjWork = UINT64_MAX;
        for (uint32_t l = 0; l < B; ++l) {
            uint64_t st = available[l];
            for (auto p : nodes[u].pred)
                st = std::max(st, finishTime[p] + (assignedLane[p] != l ? xLanePen : 0u));
            const uint64_t projWork = laneWork[l] + lanePendingComp[l] + compW;
            uint64_t commitPen = 0;
            if (compC > 0 && commitScale > 0.0) {
                const double share = std::clamp(double(compC) / std::max(1.0, 0.08 * avgLaneCommit), 0.35, 1.8);
                commitPen = static_cast<uint64_t>(std::llround(double(laneCommitWork[l] + compC) * commitScale * share));
            }
            const uint64_t sc = st + lanePendingComp[l] + compW + (l == homeL ? 0u : homeAffBonus / 2) + commitPen;
            if (sc < bestScore || (sc == bestScore && projWork < bestProjWork)) {
                bestScore = sc;
                bestProjWork = projWork;
                bestL = l;
            }
        }
        return bestL;
    };

    while (!ready.empty()) {
        const uint32_t u = ready.top().second;
        ready.pop();
        const uint32_t localIdx = static_cast<uint32_t>(outTasks.size() - baseTaskId);
        uint32_t pickL = static_cast<uint32_t>(nodes[u].part % B);
        const uint64_t uWeight = weightOf(u);
        if (nodes[u].exportComp != UINT32_MAX) {
            if (const auto it = compToLane.find(nodes[u].exportComp); it != compToLane.end()) {
                pickL = it->second;
                lanePendingComp[pickL] = lanePendingComp[pickL] > uWeight ? (lanePendingComp[pickL] - uWeight) : 0u;
            } else {
                const uint64_t compW = compTotalWork[nodes[u].exportComp];
                const uint64_t compC = compTotalCommit[nodes[u].exportComp];
                pickL = pickBestCompLane(u, compW, compC);
                compToLane.emplace(nodes[u].exportComp, pickL);
                if (compW > uWeight) lanePendingComp[pickL] += (compW - uWeight);
                laneCommitWork[pickL] += compC;
            }
        } else {
            pickL = pickBestLane(u);
            laneCommitWork[pickL] += nodes[u].commitCost;
        }

        uint64_t startT = available[pickL];
        for (auto p : nodes[u].pred)
            startT = std::max(startT, finishTime[p] + (assignedLane[p] != pickL ? xLanePen : 0u));
        finishTime[u] = startT + weightOf(u);
        available[pickL] = finishTime[u];
        laneWork[pickL] += weightOf(u);
        assignedLane[u] = pickL;
        assignedLocalIdx[u] = localIdx;
        taskCluster.push_back(u);

        auto& task = outTasks.emplace_back();
        task.id = baseTaskId + localIdx;
        task.thread = static_cast<uint32_t>(islandId * B + pickL);
        task.homeCcd = physicalCcd;
        task.homeIsland = islandId;
        task.step = ++laneStep[pickL];
        task.slotBegin = outComputeOrder.size();
        std::ranges::sort(nodes[u].members, {}, [&](NodeId m) { return origComputeRank[m]; });
        outComputeOrder.insert(outComputeOrder.end(), nodes[u].members.begin(), nodes[u].members.end());
        task.slotCount = nodes[u].members.size();
        task.cost = nodes[u].cost;
        task.bLevel = bottom[u];
        task.hasTop = (nodes[u].eventClass == EventClass::Top);
        task.fixedWorker = (nodes[u].expWriter != 0);

        uint64_t* ancU = strictAnc.data() + static_cast<std::size_t>(localIdx) * bitWords;
        std::ranges::fill(baseAnc, 0);
        if (lastTaskOnLane[pickL] != UINT32_MAX) {
            const uint32_t prevT = lastTaskOnLane[pickL];
            const uint64_t* ancP = strictAnc.data() + static_cast<std::size_t>(prevT) * bitWords;
            for (std::size_t w = 0; w < bitWords; ++w)
                baseAnc[w] |= ancP[w];
            baseAnc[prevT >> 6] |= (uint64_t{1} << (prevT & 63));
        }
        std::vector<uint32_t> predLocal;
        predLocal.reserve(nodes[u].pred.size());
        for (auto p : nodes[u].pred)
            predLocal.push_back(assignedLocalIdx[p]);
        std::ranges::sort(predLocal, std::greater{});
        for (uint32_t pIdx : predLocal) {
            const uint64_t* ancP = strictAnc.data() + static_cast<std::size_t>(pIdx) * bitWords;
            if ((baseAnc[pIdx >> 6] & (uint64_t{1} << (pIdx & 63))) == 0) {
                const auto& pTask = outTasks[baseTaskId + pIdx];
                if (pTask.thread != task.thread)
                    task.waits.push_back({pTask.thread, pTask.step});
                baseAnc[pIdx >> 6] |= (uint64_t{1} << (pIdx & 63));
                for (std::size_t w = 0; w < bitWords; ++w)
                    baseAnc[w] |= ancP[w];
            }
        }
        std::copy(baseAnc.begin(), baseAnc.end(), ancU);
        lastTaskOnLane[pickL] = localIdx;

        for (auto v : nodes[u].succ)
            if (--remaining[v] == 0)
                ready.emplace(bottom[v], v);
    }

    // Wave 11/12 (P11C-2 / P12C-2): Lower-Level Stochastic Augmented-DAG Lane-Order Refiner.
    // Optimizes exact 0.65 E[M_k] + 0.25 CVaR_0.95(M_k) + 0.10 max_w E[M_k|w] across K aligned
    // workload scenarios (or deterministic 1-scenario when GRHSIM_ISLAND_SCENARIO_SCHED=1 without file),
    // preserving multi-task exportComp integrity, Commit-owner balance, and strict augmented-DAG acyclicity.
    if (enableStochSched && B > 1 && M >= 4 && taskCluster.size() == M && origSnap.origDur.size() == K * origSnap.nScen) {
        const std::size_t nScen = origSnap.nScen;
        const auto& scenProb = origSnap.scenProb;
        const auto& scenWl = origSnap.scenWl;
        std::array<double, 3> wlProbSum{0.0, 0.0, 0.0};
        for (std::size_t k = 0; k < nScen; ++k)
            wlProbSum[std::min<uint8_t>(scenWl[k], 2u)] += scenProb[k];

        // Sum clamped per-supernode scenario durations over each task's members (zero pure_comb collapse!).
        std::vector<double> dur(M * nScen, 0.0);
        for (uint32_t i = 0; i < M; ++i) {
            double* dst = dur.data() + static_cast<std::size_t>(i) * nScen;
            for (NodeId m : nodes[taskCluster[i]].members) {
                if (const auto it = origSnap.nodeToLocal.find(m); it != origSnap.nodeToLocal.end()) {
                    const float* src = origSnap.origDur.data() + static_cast<std::size_t>(it->second) * nScen;
                    for (std::size_t k = 0; k < nScen; ++k) dst[k] += double(src[k]);
                }
            }
        }
        const double xLanePenD = (scenTblPtr && scenTblPtr->numScenarios > 0) ? 120.0 : double(xLanePen);

        std::vector<std::vector<uint32_t>> semPred(M), semSucc(M);
        std::vector<uint32_t> laneOf(M, 0u);
        std::vector<std::vector<uint32_t>> laneTasks(B);
        std::vector<uint8_t> taskFixedComp(M, 0u);
        std::vector<uint64_t> taskCommit(M, 0u);
        for (uint32_t i = 0; i < M; ++i) {
            const uint32_t u = taskCluster[i];
            laneOf[i] = assignedLane[u];
            laneTasks[laneOf[i]].push_back(i);
            taskCommit[i] = nodes[u].commitCost;
            if (nodes[u].exportComp != UINT32_MAX && compTaskCount[nodes[u].exportComp] > 1)
                taskFixedComp[i] = 1u;
            semPred[i].reserve(nodes[u].pred.size());
            for (auto p : nodes[u].pred) semPred[i].push_back(assignedLocalIdx[p]);
            semSucc[i].reserve(nodes[u].succ.size());
            for (auto v : nodes[u].succ) semSucc[i].push_back(assignedLocalIdx[v]);
        }

        const uint64_t initMaxCommit = laneCommitWork.empty() ? 0u : *std::ranges::max_element(laneCommitWork);
        const double meanCommit = B ? (double(totalCommitCost) / double(B)) : 0.0;
        const double commitCeiling = std::max(double(initMaxCommit) * 1.05, meanCommit * 1.20);

        // Reusable Kahn + multi-scenario augmented-DAG evaluator buffers.
        std::vector<uint32_t> indeg(M), lanePrev(M), laneNext(M), qBuf, topoBuf;
        qBuf.reserve(M);
        topoBuf.reserve(M);
        std::vector<double> ft(M * nScen, 0.0);
        std::vector<std::pair<double, double>> scenSort(nScen);
        std::vector<double> critWeight(M, 0.0), estMean(M, 0.0);

        auto evalAugDag = [&](bool computeCrit, double& outObj) -> bool {
            std::ranges::fill(lanePrev, UINT32_MAX);
            std::ranges::fill(laneNext, UINT32_MAX);
            for (uint32_t l = 0; l < B; ++l) {
                const auto& lt = laneTasks[l];
                for (std::size_t r = 0; r < lt.size(); ++r) {
                    if (r > 0) lanePrev[lt[r]] = lt[r - 1];
                    if (r + 1 < lt.size()) laneNext[lt[r]] = lt[r + 1];
                }
            }
            qBuf.clear();
            topoBuf.clear();
            for (uint32_t i = 0; i < M; ++i) {
                const uint32_t d = static_cast<uint32_t>(semPred[i].size()) + (lanePrev[i] != UINT32_MAX ? 1u : 0u);
                indeg[i] = d;
                if (d == 0) qBuf.push_back(i);
            }
            for (std::size_t qh = 0; qh < qBuf.size(); ++qh) {
                const uint32_t u = qBuf[qh];
                topoBuf.push_back(u);
                for (uint32_t v : semSucc[u])
                    if (--indeg[v] == 0) qBuf.push_back(v);
                if (laneNext[u] != UINT32_MAX)
                    if (--indeg[laneNext[u]] == 0) qBuf.push_back(laneNext[u]);
            }
            if (topoBuf.size() != M) return false; // cycle detected -> reject!

            for (uint32_t u : topoBuf) {
                double* ftU = ft.data() + static_cast<std::size_t>(u) * nScen;
                const double* dU = dur.data() + static_cast<std::size_t>(u) * nScen;
                if (lanePrev[u] != UINT32_MAX) {
                    const double* ftLP = ft.data() + static_cast<std::size_t>(lanePrev[u]) * nScen;
                    std::copy(ftLP, ftLP + nScen, ftU);
                } else {
                    std::fill(ftU, ftU + nScen, 0.0);
                }
                const uint32_t lu = laneOf[u];
                for (uint32_t p : semPred[u]) {
                    const double* ftP = ft.data() + static_cast<std::size_t>(p) * nScen;
                    const double pen = (laneOf[p] != lu) ? xLanePenD : 0.0;
                    for (std::size_t k = 0; k < nScen; ++k) {
                        const double cand = ftP[k] + pen;
                        if (cand > ftU[k]) ftU[k] = cand;
                    }
                }
                for (std::size_t k = 0; k < nScen; ++k) ftU[k] += dU[k];
            }

            double eMax = 0.0;
            std::array<double, 3> wlSum{0.0, 0.0, 0.0};
            if (computeCrit) {
                std::ranges::fill(critWeight, 0.0);
                for (uint32_t i = 0; i < M; ++i) {
                    const double* ftI = ft.data() + static_cast<std::size_t>(i) * nScen;
                    const double* dI = dur.data() + static_cast<std::size_t>(i) * nScen;
                    double acc = 0.0;
                    for (std::size_t k = 0; k < nScen; ++k) acc += scenProb[k] * (ftI[k] - dI[k]);
                    estMean[i] = acc;
                }
            }
            for (std::size_t k = 0; k < nScen; ++k) {
                double mk = 0.0;
                uint32_t argMax = 0u;
                for (uint32_t i = 0; i < M; ++i) {
                    const double v = ft[static_cast<std::size_t>(i) * nScen + k];
                    if (v > mk) { mk = v; argMax = i; }
                }
                const double pr = scenProb[k];
                eMax += pr * mk;
                wlSum[std::min<uint8_t>(scenWl[k], 2u)] += pr * mk;
                scenSort[k] = {mk, pr};
                if (computeCrit) {
                    // Backtrack one tight critical path for scenario k.
                    uint32_t cur = argMax;
                    for (std::size_t hops = 0; hops < M; ++hops) {
                        critWeight[cur] += pr;
                        const double stCur = ft[static_cast<std::size_t>(cur) * nScen + k] -
                                             dur[static_cast<std::size_t>(cur) * nScen + k];
                        if (stCur <= 1e-6) break;
                        uint32_t bestPrev = UINT32_MAX;
                        double bestDiff = 1e30;
                        if (lanePrev[cur] != UINT32_MAX) {
                            const double diff = std::abs(ft[static_cast<std::size_t>(lanePrev[cur]) * nScen + k] - stCur);
                            if (diff < bestDiff) { bestDiff = diff; bestPrev = lanePrev[cur]; }
                        }
                        for (uint32_t p : semPred[cur]) {
                            const double pen = (laneOf[p] != laneOf[cur]) ? xLanePenD : 0.0;
                            const double diff = std::abs(ft[static_cast<std::size_t>(p) * nScen + k] + pen - stCur);
                            if (diff < bestDiff) { bestDiff = diff; bestPrev = p; }
                        }
                        if (bestPrev == UINT32_MAX || bestDiff > 1e-3) break;
                        cur = bestPrev;
                    }
                }
            }
            std::ranges::sort(scenSort, std::greater{}, [](const auto& kv) { return kv.first; });
            double tailMass = 0.0, tailWeighted = 0.0;
            constexpr double kTailAlpha = 0.05;
            for (const auto& [mk, pr] : scenSort) {
                const double take = std::min(pr, kTailAlpha - tailMass);
                if (take <= 0.0) break;
                tailWeighted += take * mk;
                tailMass += take;
                if (tailMass >= kTailAlpha - 1e-9) break;
            }
            const double cvar95 = tailMass > 1e-9 ? (tailWeighted / tailMass) : eMax;
            double maxWl = 0.0;
            for (std::size_t w = 0; w < 3; ++w)
                if (wlProbSum[w] > 1e-9) maxWl = std::max(maxWl, wlSum[w] / wlProbSum[w]);
            double commitPen = 0.0;
            if (enableP2Balance && totalCommitCost > 0) {
                uint64_t mxC = 0;
                for (uint64_t c : laneCommitWork) mxC = std::max(mxC, c);
                if (double(mxC) > commitCeiling)
                    commitPen = (double(mxC) - commitCeiling) * commitScale * 2.0;
            }
            outObj = 0.65 * eMax + 0.25 * cvar95 + 0.10 * maxWl + commitPen;
            return true;
        };

        double curObj = 0.0;
        if (evalAugDag(/*computeCrit=*/true, curObj)) {
            const double initObj = curObj;
            std::size_t evalCount = 0, acceptedMoves = 0;
            constexpr std::size_t kMaxEvals = 600;
            const std::size_t maxLaneTasks = std::max<std::size_t>(4, (M * 13 + 10 * B - 1) / (10 * B));
            const std::size_t minLaneTasks = (M * 6) / (10 * B);
            std::vector<uint32_t> critOrder(M);
            std::iota(critOrder.begin(), critOrder.end(), 0u);
            for (unsigned pass = 0; pass < 4 && evalCount < kMaxEvals; ++pass) {
                std::ranges::stable_sort(critOrder, std::greater{}, [&](uint32_t i) { return critWeight[i]; });
                std::size_t passMoves = 0;
                for (uint32_t idx = 0; idx < M && evalCount < kMaxEvals; ++idx) {
                    const uint32_t u = critOrder[idx];
                    if (critWeight[u] <= 1e-4 || taskFixedComp[u]) continue;
                    const uint32_t curL = laneOf[u];
                    auto& srcVec = laneTasks[curL];
                    const auto itPos = std::ranges::find(srcVec, u);
                    if (itPos == srcVec.end()) continue;
                    const std::size_t curPos = static_cast<std::size_t>(itPos - srcVec.begin());

                    // Move C (P12C-2 Astra §3.3): Same-lane non-adjacent priority jump + adjacent bubble-up
                    // to eliminate multi-task head-of-line blocking on critical lanes in ONE move!
                    if (curPos > 0) {
                        std::size_t earliestPos = 0;
                        for (std::size_t r = curPos; r-- > 0;) {
                            const uint32_t cand = srcVec[r];
                            if (std::ranges::find(semPred[u], cand) != semPred[u].end()) {
                                earliestPos = r + 1;
                                break;
                            }
                        }
                        bool jumped = false;
                        if (earliestPos + 1 < curPos) {
                            // Try jumping directly to earliestPos right after u's latest direct same-lane pred.
                            srcVec.erase(srcVec.begin() + static_cast<std::ptrdiff_t>(curPos));
                            srcVec.insert(srcVec.begin() + static_cast<std::ptrdiff_t>(earliestPos), u);
                            double trialObj = 0.0;
                            ++evalCount;
                            if (evalAugDag(false, trialObj) && trialObj + 1e-3 < curObj) {
                                curObj = trialObj;
                                ++acceptedMoves;
                                ++passMoves;
                                evalAugDag(true, curObj);
                                jumped = true;
                            } else {
                                srcVec.erase(srcVec.begin() + static_cast<std::ptrdiff_t>(earliestPos));
                                srcVec.insert(srcVec.begin() + static_cast<std::ptrdiff_t>(curPos), u);
                            }
                        }
                        if (jumped) continue;
                        const uint32_t prev = srcVec[curPos - 1];
                        if (std::ranges::find(semPred[u], prev) == semPred[u].end()) {
                            std::swap(srcVec[curPos - 1], srcVec[curPos]);
                            double trialObj = 0.0;
                            ++evalCount;
                            if (evalAugDag(false, trialObj) && trialObj + 1e-3 < curObj) {
                                curObj = trialObj;
                                ++acceptedMoves;
                                ++passMoves;
                                evalAugDag(true, curObj);
                                continue;
                            }
                            std::swap(srcVec[curPos - 1], srcVec[curPos]);
                        }
                    }

                    // Move A + B: Cross-lane producer/consumer co-location + least-loaded lane offload
                    // (bounded by per-lane task-count balance guard to prevent 15..75 lane over-packing!).
                    if (srcVec.size() <= minLaneTasks) continue;
                    std::vector<uint32_t> candLanes;
                    auto addCand = [&](uint32_t l) {
                        if (l < B && l != curL &&
                            (laneTasks[l].size() < maxLaneTasks ||
                             (srcVec.size() > maxLaneTasks && laneTasks[l].size() + 1 < srcVec.size())) &&
                            std::ranges::find(candLanes, l) == candLanes.end())
                            candLanes.push_back(l);
                    };
                    for (uint32_t p : semPred[u]) addCand(laneOf[p]);
                    for (uint32_t v : semSucc[u]) addCand(laneOf[v]);
                    // Also add the 2 lanes with earliest end-of-lane expected finish time.
                    std::array<std::pair<double, uint32_t>, 2> lightLanes{{{1e30, UINT32_MAX}, {1e30, UINT32_MAX}}};
                    for (uint32_t l = 0; l < B; ++l) {
                        if (l == curL) continue;
                        double endMean = 0.0;
                        if (!laneTasks[l].empty()) {
                            const uint32_t lastT = laneTasks[l].back();
                            for (std::size_t k = 0; k < nScen; ++k)
                                endMean += scenProb[k] * ft[static_cast<std::size_t>(lastT) * nScen + k];
                        }
                        if (endMean < lightLanes[0].first) {
                            lightLanes[1] = lightLanes[0];
                            lightLanes[0] = {endMean, l};
                        } else if (endMean < lightLanes[1].first) {
                            lightLanes[1] = {endMean, l};
                        }
                    }
                    if (lightLanes[0].second != UINT32_MAX) addCand(lightLanes[0].second);
                    if (lightLanes[1].second != UINT32_MAX) addCand(lightLanes[1].second);
                    if (candLanes.size() > 4) candLanes.resize(4);

                    uint32_t bestL = curL;
                    std::size_t bestPos = curPos;
                    double bestObj = curObj;
                    srcVec.erase(srcVec.begin() + static_cast<std::ptrdiff_t>(curPos));
                    laneCommitWork[curL] -= taskCommit[u];
                    for (uint32_t dstL : candLanes) {
                        if (evalCount >= kMaxEvals) break;
                        auto& dstVec = laneTasks[dstL];
                        std::size_t ins = 0;
                        while (ins < dstVec.size() && estMean[dstVec[ins]] < estMean[u]) ++ins;
                        laneOf[u] = dstL;
                        laneCommitWork[dstL] += taskCommit[u];
                        for (std::size_t tryPos : {ins, ins > 0 ? ins - 1 : ins}) {
                            if (tryPos == ins - 1 && ins == 0) continue;
                            if (evalCount >= kMaxEvals) break;
                            dstVec.insert(dstVec.begin() + static_cast<std::ptrdiff_t>(tryPos), u);
                            double trialObj = 0.0;
                            ++evalCount;
                            if (evalAugDag(false, trialObj) && trialObj + 1e-3 < bestObj) {
                                bestObj = trialObj;
                                bestL = dstL;
                                bestPos = tryPos;
                            }
                            dstVec.erase(dstVec.begin() + static_cast<std::ptrdiff_t>(tryPos));
                        }
                        laneCommitWork[dstL] -= taskCommit[u];
                    }
                    if (bestL != curL) {
                        laneOf[u] = bestL;
                        laneCommitWork[bestL] += taskCommit[u];
                        laneTasks[bestL].insert(laneTasks[bestL].begin() + static_cast<std::ptrdiff_t>(bestPos), u);
                        curObj = bestObj;
                        ++acceptedMoves;
                        ++passMoves;
                        evalAugDag(true, curObj);
                    } else {
                        laneOf[u] = curL;
                        laneCommitWork[curL] += taskCommit[u];
                        srcVec.insert(srcVec.begin() + static_cast<std::ptrdiff_t>(curPos), u);
                    }
                }
                if (passMoves == 0) break;
            }

            if (acceptedMoves > 0 && evalAugDag(false, curObj)) {
                // Rebuild outTasks[baseTaskId .. baseTaskId + M - 1] AND outComputeOrder[baseComputeBegin ..]
                // in refined topological order with contiguous slotBegin/slotCount and minimal waits.
                std::vector<MTask> origTasks(outTasks.begin() + static_cast<std::ptrdiff_t>(baseTaskId),
                                             outTasks.begin() + static_cast<std::ptrdiff_t>(baseTaskId + M));
                std::vector<NodeId> origOrder(outComputeOrder.begin() + static_cast<std::ptrdiff_t>(baseComputeBegin),
                                              outComputeOrder.end());
                outComputeOrder.resize(baseComputeBegin);
                std::vector<uint32_t> oldToNew(M, UINT32_MAX);
                std::ranges::fill(strictAnc, 0);
                std::ranges::fill(lastTaskOnLane, UINT32_MAX);
                std::ranges::fill(laneStep, 0);
                for (uint32_t newIdx = 0; newIdx < M; ++newIdx) {
                    const uint32_t oldIdx = topoBuf[newIdx];
                    oldToNew[oldIdx] = newIdx;
                    const uint32_t l = laneOf[oldIdx];
                    const std::size_t relBegin = origTasks[oldIdx].slotBegin - baseComputeBegin;
                    const std::size_t cnt = origTasks[oldIdx].slotCount;
                    MTask nt = std::move(origTasks[oldIdx]);
                    nt.id = baseTaskId + newIdx;
                    nt.thread = static_cast<uint32_t>(islandId * B + l);
                    nt.step = ++laneStep[l];
                    nt.slotBegin = outComputeOrder.size();
                    outComputeOrder.insert(outComputeOrder.end(),
                                           origOrder.begin() + static_cast<std::ptrdiff_t>(relBegin),
                                           origOrder.begin() + static_cast<std::ptrdiff_t>(relBegin + cnt));
                    nt.waits.clear();

                    uint64_t* ancU = strictAnc.data() + static_cast<std::size_t>(newIdx) * bitWords;
                    std::ranges::fill(baseAnc, 0);
                    if (lastTaskOnLane[l] != UINT32_MAX) {
                        const uint32_t prevT = lastTaskOnLane[l];
                        const uint64_t* ancP = strictAnc.data() + static_cast<std::size_t>(prevT) * bitWords;
                        for (std::size_t w = 0; w < bitWords; ++w) baseAnc[w] |= ancP[w];
                        baseAnc[prevT >> 6] |= (uint64_t{1} << (prevT & 63));
                    }
                    std::vector<uint32_t> predNew;
                    predNew.reserve(semPred[oldIdx].size());
                    for (uint32_t pOld : semPred[oldIdx]) predNew.push_back(oldToNew[pOld]);
                    std::ranges::sort(predNew, std::greater{});
                    for (uint32_t pNew : predNew) {
                        const uint64_t* ancP = strictAnc.data() + static_cast<std::size_t>(pNew) * bitWords;
                        if ((baseAnc[pNew >> 6] & (uint64_t{1} << (pNew & 63))) == 0) {
                            const auto& pTask = outTasks[baseTaskId + pNew];
                            if (pTask.thread != nt.thread)
                                nt.waits.push_back({pTask.thread, pTask.step});
                            baseAnc[pNew >> 6] |= (uint64_t{1} << (pNew & 63));
                            for (std::size_t w = 0; w < bitWords; ++w) baseAnc[w] |= ancP[w];
                        }
                    }
                    std::copy(baseAnc.begin(), baseAnc.end(), ancU);
                    lastTaskOnLane[l] = newIdx;
                    outTasks[baseTaskId + newIdx] = std::move(nt);
                }
                if (std::getenv("GRHSIM_MTASK_DEBUG") && std::getenv("GRHSIM_MTASK_DEBUG")[0] == '1') {
                    std::fprintf(stderr,
                                 "  [isl %u stoch-sched] K=%zu moves=%zu evals=%zu J=%.1f->%.1f (%.2f%%)\n",
                                 islandId, nScen, acceptedMoves, evalCount, initObj, curObj,
                                 initObj > 1e-6 ? 100.0 * (curObj - initObj) / initObj : 0.0);
                }
            }
        }
    }

    if (totalCommitCost > 0 && std::getenv("GRHSIM_MTASK_DEBUG") && std::getenv("GRHSIM_MTASK_DEBUG")[0] == '1') {
        const uint64_t maxC = *std::ranges::max_element(laneCommitWork);
        const double meanC = double(totalCommitCost) / double(std::max<uint32_t>(1, B));
        std::fprintf(stderr, "  [isl %u p2-commit] skew=%.2fx (max=%llu mean=%.0f) lanes=[",
                     islandId, meanC > 0 ? double(maxC) / meanC : 1.0,
                     static_cast<unsigned long long>(maxC), meanC);
        for (uint32_t l = 0; l < B; ++l)
            std::fprintf(stderr, "%s%llu", l ? "," : "", static_cast<unsigned long long>(laneCommitWork[l]));
        std::fprintf(stderr, "]\n");
    }
}

} // namespace wolvrix::lib::transform::partition
