#include "state-cut.hpp"

#include "../repcut-placement.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "effect-census.hpp"
#include "transform/grhsim-guide/size.hpp"

#include <bit>
#include <cstdlib>
#include <random>
#include <ranges>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
using HyperGraph = transform::detail::HyperGraph;
using Indices = std::vector<uint32_t>;
constexpr uint32_t none = UINT32_MAX;
void unique(Indices &x) {
    std::sort(x.begin(), x.end());
    x.erase(std::unique(x.begin(), x.end()), x.end());
}
std::vector<Indices> incident(const HyperGraph &h) {
    std::vector<Indices> inc(h.nodeWeights.size());
    for (unsigned e = 0; e < h.edges.size(); ++e)
        for (auto n : h.edges[e].nodes)
            inc[n].push_back(e);
    return inc;
}
// Match pairs on small heavy hyperedges. Use the production native placement
// at the coarsest level. Refine connectivity on each uncoarsening step.
Indices solve(const HyperGraph &h, unsigned p, int depth = 0) {
    auto inc = incident(h);
    auto n = h.nodeWeights.size();
    uint64_t total = std::accumulate(h.nodeWeights.begin(), h.nodeWeights.end(), uint64_t{});
    Indices order(n);
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(),
                     [&](auto i, auto j) { return h.nodeWeights[i] > h.nodeWeights[j]; });
    Indices part(n, none);
    HyperGraph coarse;
    std::vector<double> scores(n);
    Indices seen;
    for (auto i : order)
        if (part[i] == none) {
            seen.clear();
            for (auto e : inc[i]) {
                auto &edge = h.edges[e];
                if (edge.nodes.size() > 32)
                    continue;
                for (auto j : edge.nodes)
                    if (j != i && part[j] == none &&
                        h.nodeWeights[i] + h.nodeWeights[j] <= total / (24 * p)) {
                        if (!scores[j])
                            seen.push_back(j);
                        scores[j] += double(edge.weight) / (edge.nodes.size() - 1);
                    }
            }
            auto best = i;
            for (auto j : seen)
                if (scores[j] > scores[best])
                    best = j;
            for (auto j : seen)
                scores[j] = 0;
            part[best] = part[i] = coarse.nodeWeights.size();
            coarse.nodeWeights.push_back(h.nodeWeights[i] + (i == best ? 0 : h.nodeWeights[best]));
        }
    if (n > p * 64 && coarse.nodeWeights.size() < n * .97 && depth < 20) {
        for (auto &e : h.edges) {
            Indices nodes;
            for (auto i : e.nodes)
                nodes.push_back(part[i]);
            unique(nodes);
            if (nodes.size() > 1)
                coarse.edges.push_back({std::move(nodes), e.weight});
        }
        auto top = solve(coarse, p, depth + 1);
        for (auto &i : part)
            i = top[i];
    } else {
        RepcutOptions opt;
        opt.partitionCount = p;
        opt.imbalanceFactor = .015;
        part = balancedPartition(h, opt);
    }
    std::vector<uint64_t> load(p);
    Indices count(h.edges.size() * p);
    for (auto i : order) {
        load[part[i]] += h.nodeWeights[i];
        for (auto e : inc[i])
            ++count[e * p + part[i]];
    }
    for (int iter = 0; iter < 4; ++iter) {
        for (auto i : order) {
            auto a = part[i], best = a;
            int64_t score = 0;
            for (unsigned b = 0; b < p; ++b)
                if (b != a && load[b] + h.nodeWeights[i] <= 1.015 * total / p) {
                    int64_t gain = 0;
                    for (auto e : inc[i])
                        gain += int64_t(h.edges[e].weight) * ((count[e * p + a] == 1) - (count[e * p + b] == 0));
                    if (gain > score || (gain == score && load[b] + h.nodeWeights[i] < load[best]))
                        best = b, score = gain;
                }
            if (best == a)
                continue;
            for (auto e : inc[i])
                --count[e * p + a], ++count[e * p + best];
            load[a] -= h.nodeWeights[i];
            load[best] += h.nodeWeights[i];
            part[i] = best;
        }
        std::reverse(order.begin(), order.end());
    }
    return part;
}
struct KeyHash {
    size_t operator()(const Indices &x) const {
        size_t v = x.size();
        for (auto i : x)
            v = (v ^ i) * 1099511628211ULL;
        return v;
    }
};

// Reference counts count immediate live users, not paths. Adding/removing a
// root visits only the difference between the old and new backward closures.
class Closures {
    const std::vector<Indices>& inputs_;
    const Indices& cost_;
    const std::vector<Indices>& roots_;
    std::vector<Indices> users_;
    std::vector<uint64_t> members_;
    Indices work_;

    void update(uint32_t root, uint32_t p, bool add) {
        auto& refs = users_[p];
        work_ = roots_[root];
        while (!work_.empty()) {
            const auto op = work_.back();
            work_.pop_back();
            if (add ? refs[op]++ != 0 : --refs[op] != 0) continue;
            members_[op] ^= uint64_t{1} << p;
            if (add) load[p] += cost_[op];
            else load[p] -= cost_[op];
            work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
        }
    }

public:
    std::vector<uint64_t> load;
    Closures(const std::vector<Indices>& inputs, const Indices& cost, const std::vector<Indices>& roots,
             const Indices& part, uint32_t p)
        : inputs_(inputs), cost_(cost), roots_(roots), users_(p, Indices(cost.size())),
          members_(cost.size()), load(p) {
        for (uint32_t v = 0; v < part.size(); ++v) update(v, part[v], true);
    }

    void refine(Indices& part, const HyperGraph& h) {
        const auto p = load.size();
        // A slice containing an operation already contains all of its inputs.
        // Visit each new operation once for all candidates, dropping each
        // destination as soon as the added subgraph no longer fits.
        Indices seen(cost_.size());
        uint32_t stamp = 0;
        std::vector<uint64_t> projected(p);
        const auto trial = [&](uint32_t root, uint64_t candidates, uint64_t limit) {
            if (!++stamp) {
                std::ranges::fill(seen, 0);
                ++stamp;
            }
            projected = load;
            work_ = roots_[root];
            while (candidates && !work_.empty()) {
                const auto op = work_.back();
                work_.pop_back();
                auto missing = candidates & ~members_[op];
                if (!missing || seen[op] == stamp) continue;
                seen[op] = stamp;
                for (; missing; missing &= missing - 1) {
                    const auto dst = std::countr_zero(missing);
                    projected[dst] += cost_[op];
                    if (projected[dst] > limit) candidates &= ~(uint64_t{1} << dst);
                }
                work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
            }
            return candidates;
        };
        Indices order(part.size());
        std::iota(order.begin(), order.end(), 0);
        std::ranges::stable_sort(order, std::greater{}, [&](auto v) { return h.nodeWeights[v]; });
        const auto inc = incident(h);
        Indices pins(h.edges.size() * p);
        for (auto v : order)
            for (auto e : inc[v]) ++pins[e * p + part[v]];
        for (unsigned pass = 0; pass < 4; ++pass) {
            const double average = double(std::accumulate(load.begin(), load.end(), uint64_t{})) / p;
            if (*std::ranges::max_element(load) <= average * 1.035) break;
            const double limit = average * (pass < 2 ? 1.02 : 1.01);
            for (auto v : order) {
                const auto src = part[v];
                const auto before = load[src];
                if (before <= limit) continue;
                update(v, src, false);
                const auto removed = before - load[src];
                uint32_t best = src;
                double score = 0;
                if (removed) {
                    uint32_t light = none, second = none;
                    for (uint32_t dst = 0; dst < p; ++dst) {
                        if (dst == src || load[dst] >= average) continue;
                        if (light == none || load[dst] < load[light]) {
                            second = light;
                            light = dst;
                        } else if (second == none || load[dst] < load[second]) second = dst;
                    }
                    uint64_t candidates = 0;
                    for (uint32_t dst = 0; dst < p; ++dst) {
                        if (dst == src || load[dst] >= average) continue;
                        if (dst == light || dst == second ||
                            std::ranges::any_of(inc[v], [&](auto e) { return pins[e * p + dst]; }))
                            candidates |= uint64_t{1} << dst;
                    }
                    for (auto bits = trial(v, candidates, static_cast<uint64_t>(limit)); bits; bits &= bits - 1) {
                        const auto dst = std::countr_zero(bits);
                        double loss = projected[dst] - load[dst];
                        for (auto e : inc[v])
                            loss += double(h.edges[e].weight) * ((pins[e*p+dst] == 0) - (pins[e*p+src] == 1));
                        const auto value = loss / removed + load[dst] / average;
                        if (value < score || best == src) {
                            best = dst;
                            score = value;
                        }
                    }
                }
                if (best != src && (pass >= 2 || score < 2.25 + pass)) {
                    for (auto e : inc[v]) {
                        --pins[e*p+src];
                        ++pins[e*p+best];
                    }
                    part[v] = best;
                }
                update(v, part[v], true);
            }
        }
    }

    uint64_t members(uint32_t op) const { return members_[op]; }
};

// Keep cardinality exact on every swap. First minimize overload, then the
// weighted cut between cache groups. Fixed seeds make the assignment reproducible.
Indices groupWorkers(const std::vector<uint64_t>& load, const std::vector<uint64_t>& traffic, unsigned groups) {
    const auto p = load.size(), cores = p / groups;
    Indices lanes(p);
    std::iota(lanes.begin(), lanes.end(), 0);
    if (groups == 1 || cores == 1 || p % groups) return lanes;
    const double mean = double(std::accumulate(load.begin(), load.end(), uint64_t{})) / groups;
    const auto penalty = [&](double cost) { return std::max(0., std::abs(cost - mean) - .02 * mean); };
    std::mt19937 random(17);
    Indices result;
    using Score = std::pair<double, int64_t>;
    Score best{INFINITY, 0};
    for (unsigned trial = 0; trial < 32; ++trial) {
        if (trial) std::shuffle(lanes.begin(), lanes.end(), random);
        std::vector<double> sums(groups);
        Score score{};
        for (unsigned i = 0; i < p; ++i) {
            sums[lanes[i]/cores] += load[i];
            for (unsigned j = 0; j < i; ++j)
                if (lanes[i]/cores != lanes[j]/cores) score.second += traffic[i*p+j];
        }
        for (auto sum : sums) score.first += penalty(sum);
        for (unsigned pass = 0; pass < p; ++pass) {
            auto next = score;
            unsigned a = 0, b = 0;
            for (unsigned i = 0; i < p; ++i) for (unsigned j = 0; j < i; ++j) {
                const auto x = lanes[i]/cores, y = lanes[j]/cores;
                if (x == y) continue;
                const double d = double(load[i]) - load[j];
                Score candidate = score;
                candidate.first += penalty(sums[x]-d) + penalty(sums[y]+d) - penalty(sums[x]) - penalty(sums[y]);
                for (unsigned k = 0; k < p; ++k) {
                    if (k == i || k == j) continue;
                    const auto group = lanes[k]/cores;
                    candidate.second += ((group == x) - (group == y)) *
                        (int64_t(traffic[i*p+k]) - int64_t(traffic[j*p+k]));
                }
                if (candidate < next) {
                    next = candidate;
                    a = i;
                    b = j;
                }
            }
            if (a == b) break;
            const auto d = double(load[a]) - load[b];
            sums[lanes[a]/cores] -= d;
            sums[lanes[b]/cores] += d;
            std::swap(lanes[a], lanes[b]);
            score = next;
        }
        if (score < best) {
            best = score;
            result = lanes;
        }
    }
    return result;
}
} // namespace

void cutStateCones(Graph& graph, Schedule& schedule, std::size_t threads) {
    // On larger multi-cluster pools, doubling the tail again costs more
    // replication and remote notifications than it saves in idle time.
    const unsigned slicesPerThread = schedule.cacheGroups > 1 && schedule.simThreads >= 16 ? 2 : 4;
    const auto p = static_cast<uint32_t>(std::min<std::size_t>(64, slicesPerThread * schedule.simThreads));
    if (schedule.simThreads <= 1 || schedule.simThreads > 64 || schedule.units.empty() ||
        schedule.demand || !graph.inoutPorts().empty() ||
        std::getenv("WOLVRIX_GRHSIM_NETS") || std::getenv("WOLVRIX_GRHSIM_BINDINGS") ||
        std::getenv("WOLVRIX_GRHSIM_HISTORY") || std::getenv("WOLVRIX_GRHSIM_COVERAGE")) return;

    const auto& units = schedule.units;
    const auto size = std::ranges::max(graph.operations(), {}, &OperationId::index).index + 1;
    Indices state(size, none), vertex(size, none), parent, producer(size, none), cost(size);
    std::vector<Indices> inputs(size), users(size);
    std::vector<bool> compute(size);
    auto create = [&] {
        const auto v = static_cast<uint32_t>(parent.size());
        parent.push_back(v);
        return v;
    };
    const auto root = [&](uint32_t i) {
        while (i != parent[i]) i = parent[i] = parent[parent[i]];
        return i;
    };
    const auto tie = [&](uint32_t i, uint32_t j) {
        if (i == none) return j;
        if (j == none) return i;
        i = root(i);
        j = root(j);
        return parent[std::max(i, j)] = std::min(i, j);
    };

    for (auto op : units) {
        const auto i = op.index;
        const auto kind = graph.opKind(op);
        compute[i] = true;
        cost[i] = guide::estimateEmissionSize(kind, guide::emissionSizeWidth(graph, op)).value_or(1);
        if (isWrite(kind)) {
            const auto decl = stateDeclaration(graph, op);
            auto& id = state[decl.index];
            if (id == none) id = create();
            vertex[i] = id;
        } else if (isCall(kind) || operationEffect(graph, op) == OpEffect::External) {
            vertex[i] = create();
        } else if ((!isRead(kind) && operationEffect(graph, op) != OpEffect::Pure) ||
                   graph.opResults(op).size() != 1 || kind == simplify::fixedPoint) return;
        auto token = vertex[i];
        auto operands = graph.opOperands(op);
        if (isDelayedDisplay(graph, op)) operands = operands.first(2);
        for (auto value : operands) {
            const auto def = graph.valueDef(value);
            if (!def || !compute[def.index]) continue;
            inputs[i].push_back(def.index);
            token = tie(token, producer[def.index]);
        }
        if (!graph.opResults(op).empty()) producer[i] = token;
    }
    auto serial = none;
    for (auto op : orderedEffects(graph))
        if (!relaxEffectOrder(graph, op, schedule.threadsDpi))
            serial = tie(serial, vertex[op.index]);

    // Output and Event execute outside the pool. Keep a placement root for
    // their Compute imports, including held values returned by DPI.
    std::vector<std::pair<uint32_t, uint32_t>> outputs;
    for (auto value : schedule.cones.visible) {
        const auto op = graph.valueDef(value);
        if (!op || !compute[op.index]) continue;
        auto v = create();
        tie(v, producer[op.index]);
        outputs.emplace_back(v, op.index);
    }
    Indices remap(parent.size());
    HyperGraph h;
    for (uint32_t i = 0; i < parent.size(); ++i) {
        if (root(i) == i) {
            remap[i] = h.nodeWeights.size();
            h.nodeWeights.push_back(0);
        } else remap[i] = remap[root(i)];
    }
    if (h.nodeWeights.size() < 2) return;
    std::vector<Indices> roots(h.nodeWeights.size());
    for (auto op : units) if (vertex[op.index] != none) {
        auto v = remap[vertex[op.index]];
        h.nodeWeights[v] += 64;
        roots[v].push_back(op.index);
        for (auto d : inputs[op.index]) users[d].push_back(v);
    }
    for (auto [v, i] : outputs) {
        roots[remap[v]].push_back(i);
        users[i].push_back(remap[v]);
        h.nodeWeights[remap[v]] += 64;
    }
    std::unordered_map<Indices, uint32_t, KeyHash> weights;
    std::vector<bool> saturated(size);
    for (auto op : std::views::reverse(units)) {
        const auto i = op.index;
        if (vertex[i] != none) continue;
        auto& dst = users[i];
        unique(dst);
        saturated[i] = saturated[i] || dst.size() > 64;
        if (!saturated[i] && !dst.empty()) {
            for (auto n : dst) h.nodeWeights[n] += 64 / dst.size();
            if (dst.size() > 1) ++weights[dst];
            if (isRead(graph.opKind(op))) {
                const auto decl = stateDeclaration(graph, op);
                if (state[decl.index] != none) {
                    auto pins = dst;
                    pins.push_back(remap[state[decl.index]]);
                    unique(pins);
                    if (pins.size() > 1)
                        weights[pins] += 1 + std::min<uint64_t>(16, dialect::grh::stateLogicalType(graph, decl).width / 64);
                }
            }
        }
        for (auto d : inputs[i]) {
            if (saturated[i]) saturated[d] = true;
            else if (!saturated[d]) {
                auto& x = users[d];
                x.insert(x.end(), dst.begin(), dst.end());
                if (x.size() > 256) {
                    unique(x);
                    saturated[d] = x.size() > 64;
                }
            }
        }
        Indices{}.swap(dst);
    }
    users.clear();
    for (auto& [nodes, w] : weights) h.edges.push_back({nodes, w});
    weights.clear();
    std::ranges::sort(h.edges, {}, &HyperGraph::HyperEdge::nodes);
    auto part = solve(h, p);
    Closures closure(inputs, cost, roots, part, p);
    closure.refine(part, h);
    std::vector<uint64_t> readers(size), traffic(p*p);
    for (auto op : units) {
        if (!isRead(graph.opKind(op))) continue;
        readers[stateDeclaration(graph, op).index] |= closure.members(op.index);
    }
    for (auto op : graph.operations()) {
        if (state[op.index] == none) continue;
        const auto a = part[remap[state[op.index]]];
        for (auto bits = readers[op.index] & ~(uint64_t{1} << a); bits; bits &= bits - 1) {
            const auto b = std::countr_zero(bits);
            const auto width = dialect::grh::stateLogicalType(graph, op).width;
            traffic[a*p+b] += width;
            traffic[b*p+a] += width;
        }
    }
    const auto lane = groupWorkers(closure.load, traffic, schedule.cacheGroups);
    auto& cut = *(schedule.stateCut = std::make_shared<StateCut>());
    cut.operation.resize(size);
    cut.closure.resize(p);
    for (unsigned a = 0; a < p; ++a) cut.closure[lane[a]] = closure.load[a];
    for (uint32_t i = 0; i < size; ++i)
        if (state[i] != none) cut.operation[i] = lane[part[remap[state[i]]]];

    // Preserve the original definition for observations. Replicas use the
    // already-localized operands of earlier operations in topological order.
    std::vector<Indices> copies(size);
    std::vector<ValueId> replicas;
    for (auto op : units) {
        const auto i = op.index;
        uint64_t mask = 0;
        for (auto bits = closure.members(i); bits; bits &= bits - 1)
            mask |= uint64_t{1} << lane[std::countr_zero(bits)];
        if (!mask) continue;
        const auto home = std::countr_zero(mask);
        cut.operation[i] = home;
        if (vertex[i] != none && !std::has_single_bit(mask))
            throw std::logic_error("Non-replicable effect crosses a state cut");
        const auto args = graph.opOperands(op);
        std::vector<ValueId> original(args.begin(), args.end());
        for (; mask; mask &= mask - 1) {
            const auto a = std::countr_zero(mask);
            const auto local = a == home ? op : graph.createTemporaryOperation(graph.opKind(op));
            for (uint32_t k = 0; k < original.size(); ++k) {
                auto value = original[k];
                const auto d = graph.valueDef(value);
                if (d && d.index < size && !copies[d.index].empty() && copies[d.index][a] != none)
                    value = replicas[copies[d.index][a]];
                if (local != op) graph.addOperand(local, value);
                else if (value != original[k]) graph.replaceOperand(op, k, value);
            }
            if (local == op) continue;
            const auto out = graph.opResults(op).front();
            auto copy = graph.createTemporaryValue(graph.valueLogicalType(out));
            graph.addResult(local, copy);
            const auto n = graph.opAttrRange(op).size();
            for (std::size_t j = 0; j < n; ++j) {
                const auto attr = graph.opAttrRange(op)[j];
                graph.setAttrView(local, attr.key(), attr.value());
            }
            graph.copyOpSrcLoc(local, graph, op);
            graph.copyValueSrcLoc(copy, graph, out);
            if (copies[i].empty()) copies[i].resize(p, none);
            copies[i][a] = replicas.size();
            replicas.push_back(copy);
            if (local.index >= cut.operation.size()) cut.operation.resize(local.index + 1);
            cut.operation[local.index] = a;
        }
    }
    cut.copies = replicas.size();
    annotateDecodeFamilies(graph, cut.operation);
    schedule.cones = classifyCones(graph, threads, false, {}, true);
    coarsenGraph(graph, schedule, threads);
}

void planStateWorkers(const Graph& graph, Schedule& schedule) {
    auto& cut = *schedule.stateCut;
    auto& lanes = cut.lane;
    const auto p = cut.sliceCount();
    lanes.resize(schedule.nodes.size());
    std::vector<std::vector<NodeId>> nodes(p);
    for (auto id : schedule.compute) {
        const auto& members = schedule.nodes[id].members;
        lanes[id] = cut.operation.at(members.front().index);
        for (auto op : members)
            if (cut.operation[op.index] != lanes[id]) throw std::logic_error("Mixed state-cut box");
        nodes[lanes[id]].push_back(id);
    }
    for (const auto& row : schedule.boundaries)
        if (row.producer != noNode)
            for (auto user : row.consumers)
                if (lanes[row.producer] != lanes[user]) throw std::logic_error("Cross-worker combinational boundary");

    // One independently aligned range per nonempty slice. Keep the initial
    // physical home in the task metadata, separate from the slice identity.
    auto& plan = schedule.mtasks.emplace();
    plan.simThreads = schedule.simThreads;
    Indices steps(plan.simThreads);
    std::vector<uint64_t> work(plan.simThreads);
    schedule.compute.clear();
    for (uint32_t a = 0; a < p; ++a) {
        if (nodes[a].empty()) continue;
        auto& range = plan.tasks.emplace_back();
        range.thread = a * plan.simThreads / p;
        range.id = plan.tasks.size() - 1;
        range.step = ++steps[range.thread];
        range.slotBegin = schedule.compute.size();
        range.slotCount = nodes[a].size();
        for (auto id : nodes[a]) {
            schedule.compute.push_back(id);
            range.cost += computeNodeCost(graph, schedule.nodes[id]);
            range.hasTop |= schedule.nodes[id].snEvent->kind == EventKind::Top;
        }
        plan.totalCost += range.cost;
        work[range.thread] += range.cost;
        plan.criticalPathCost = std::max(range.cost, plan.criticalPathCost);
    }
    plan.maxThreadCost = *std::ranges::max_element(work);
    cut.traffic.resize(p * p);
    for (const auto& row : schedule.states) {
        const auto a = cut.operation[row.declaration.index];
        cut.owner.push_back(a);
        for (auto id : row.writers)
            if (lanes[id] != a) throw std::logic_error("Multiple owners of one state");
        uint64_t readers = 0;
        if (!row.writers.empty() || !row.nba.empty())
            for (auto id : row.readers)
                if (lanes[id] != a) readers |= uint64_t{1} << lanes[id];
        cut.exported.push_back(readers != 0);
        cut.exports += readers != 0;
        for (; readers; readers &= readers - 1) {
            const auto width = dialect::grh::stateLogicalType(graph, row.declaration).width;
            cut.remoteBits += width;
            const auto b = std::countr_zero(readers);
            cut.traffic[a * p + b] += width;
            cut.traffic[b * p + a] += width;
            if (a * schedule.cacheGroups / p != b * schedule.cacheGroups / p) cut.crossGroupBits += width;
        }
    }
}
} // namespace wolvrix::lib::transform::partition
