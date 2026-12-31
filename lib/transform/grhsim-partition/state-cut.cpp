#include "core/generation_options.hpp"
#include "state-cut.hpp"
#include "static-predef.hpp"

#include "../repcut-placement.hpp"
#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "effect-census.hpp"
#include "event-census.hpp"
#include "transform/grhsim-guide/model.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/decode.hpp"
#include "transform/grhsim-partition/mtask.hpp"
#include "transform/grhsim-partition/war-policy.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <random>
#include <ranges>
#include <span>
#include <sstream>
#include <string_view>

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

    StaticRefineStats refineStatic(Indices& part, const HyperGraph& h, const StaticPlacement& data,
                                   const StaticPredefModel& model, uint32_t lanes) {
        return partition::refineStatic({inputs_, cost_, roots_, users_, members_, load, part}, h, data, model, lanes);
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

    struct RefineContext {
        uint32_t lanesPerIsland = 8;
        std::span<const double> rootCpVal;
        std::span<const double> rootWriterMass;
        std::span<const uint32_t> opReadState;
        std::span<const std::vector<uint32_t>> rootOwnedStates;
        std::span<const uint64_t> stateBitWidth;
        std::span<const uint64_t> stateBytes;
        std::span<const double> stateP2Weight;
        std::span<const double> stateP3Weight;
        std::span<const uint8_t> stateNoNewExport;
        std::span<const uint8_t> pinnedVertex;
        std::span<const uint32_t> topoOps;
        std::span<const std::string> vertexSymbol;
        std::size_t numTrackedStates = 0;
        bool cpAware = true;
    };

    void refineScenarios(Indices& part, const HyperGraph& h,
                         const guide::RepCutScenarioTable& scenTbl,
                         const Indices& opToUnitIdx, const Indices& statCost,
                         const RefineContext& ctx) {
        const auto p = load.size();
        const auto nVerts = part.size();
        const auto K = scenTbl.numScenarios;
        const auto nWl = std::min<std::size_t>(3, std::max<std::size_t>(1, scenTbl.numWorkloads));
        if (p <= 1 || K == 0 || nVerts == 0) {
            refine(part, h);
            return;
        }
        const double invB = 1.0 / double(std::max<uint32_t>(1u, ctx.lanesPerIsland));
        const bool useCpAware = ctx.cpAware && ctx.rootCpVal.size() == nVerts;
        const bool trackExports = ctx.cpAware && ctx.numTrackedStates > 0 &&
                                  ctx.opReadState.size() == members_.size() &&
                                  ctx.rootOwnedStates.size() == nVerts;
        const bool hasBitWidth = trackExports && ctx.stateBitWidth.size() == ctx.numTrackedStates;
        const bool hasP23Weights = trackExports && hasBitWidth &&
                                   ctx.stateBytes.size() == ctx.numTrackedStates &&
                                   ctx.stateP2Weight.size() == ctx.numTrackedStates &&
                                   ctx.stateP3Weight.size() == ctx.numTrackedStates;
        const bool hasNoNewExp = trackExports && ctx.stateNoNewExport.size() == ctx.numTrackedStates;

        std::vector<double> scT(p * K, 0.0);
        std::vector<double> wlT(p * 4, 0.0);
        std::vector<uint64_t> statLoad(p, 0);
        uint64_t totalActiveOps = 0;

        // O(1) 64-bin CP histogram per island (log-quantized) + fixed writer mass & concentration.
        double maxRootCp = 1.0;
        if (useCpAware) {
            for (double v : ctx.rootCpVal) maxRootCp = std::max(maxRootCp, v);
        }
        auto cpToBin = [&](double cp) -> uint32_t {
            if (cp <= 1e-6 || maxRootCp <= 1e-6) return 0u;
            const double ratio = std::clamp(cp / maxRootCp, 0.0, 1.0);
            return static_cast<uint32_t>(std::min<int>(63, static_cast<int>(ratio * 63.0 + 0.5)));
        };
        std::vector<uint8_t> rootCpBin(nVerts, 0u);
        std::vector<uint32_t> cpHist(p * 64, 0u);
        std::vector<uint64_t> cpMask(p, 0ull);
        std::vector<double> fixedMass(p, 0.0);
        std::vector<double> fixedSqMass(p, 0.0);
        if (useCpAware) {
            for (std::size_t v = 0; v < nVerts; ++v) {
                const uint32_t c = part[v];
                const uint32_t b = cpToBin(ctx.rootCpVal[v]);
                rootCpBin[v] = static_cast<uint8_t>(b);
                if (cpHist[c * 64 + b]++ == 0) cpMask[c] |= (uint64_t{1} << b);
                if (v < ctx.rootWriterMass.size() && ctx.rootWriterMass[v] > 0.0) {
                    const double fm = ctx.rootWriterMass[v];
                    fixedMass[c] += fm;
                    fixedSqMass[c] += fm * fm;
                }
            }
        }
        auto cpProxyOf = [&](uint32_t c) -> double {
            if (!useCpAware || cpMask[c] == 0ull) return 0.0;
            const uint32_t topBin = 63u - static_cast<uint32_t>(std::countl_zero(cpMask[c]));
            return (double(topBin) / 63.0) * maxRootCp;
        };

        struct IslandTraffic {
            double p2{}, p3{};
            int64_t exportBytes{}, readBytes{};
        };
        struct Traffic {
            std::vector<IslandTraffic> island;
            int64_t exports{}, remoteBits{};
            double p2{}, p3{};

            IslandTraffic peak() const {
                IslandTraffic mx;
                for (const auto& c : island) {
                    mx.p2 = std::max(mx.p2, c.p2);
                    mx.p3 = std::max(mx.p3, c.p3);
                    mx.exportBytes = std::max(mx.exportBytes, c.exportBytes);
                    mx.readBytes = std::max(mx.readBytes, c.readBytes);
                }
                return mx;
            }
        };
        Traffic traffic{std::vector<IslandTraffic>(p)}, trial = traffic;

        auto changeTraffic = [&](Traffic& t, uint32_t sid, uint32_t from, uint64_t oldRem,
                                 uint32_t to, uint64_t newRem) {
            if (from == to && oldRem == newRem) return;
            const int dExp = int(newRem != 0) - int(oldRem != 0);
            const int dRem = std::popcount(newRem) - std::popcount(oldRem);
            t.exports += dExp;
            if (hasBitWidth)
                t.remoteBits += dRem * static_cast<int64_t>(ctx.stateBitWidth[sid]);
            if (!hasP23Weights) return;
            const auto bytes = static_cast<int64_t>(ctx.stateBytes[sid]);
            const double w2 = ctx.stateP2Weight[sid], w3 = ctx.stateP3Weight[sid];
            t.p2 += dExp * w2;
            t.p3 += dRem * w3;
            if (oldRem) {
                t.island[from].p2 -= w2;
                t.island[from].exportBytes -= bytes;
            }
            if (newRem) {
                t.island[to].p2 += w2;
                t.island[to].exportBytes += bytes;
            }
            for (uint64_t diff = oldRem ^ newRem; diff; diff &= diff - 1) {
                const auto c = std::countr_zero(diff);
                const int sign = ((newRem >> c) & 1) ? 1 : -1;
                t.island[c].p3 += sign * w3;
                t.island[c].readBytes += sign * bytes;
            }
        };

        // Exact incremental state export & shadow-traffic tracking.
        std::vector<uint32_t> readerRefs;
        std::vector<uint64_t> readerMask;
        std::vector<uint32_t> stateOwner;
        if (trackExports) {
            readerRefs.assign(ctx.numTrackedStates * p, 0u);
            readerMask.assign(ctx.numTrackedStates, 0ull);
            stateOwner.assign(ctx.numTrackedStates, 0u);
            for (std::size_t v = 0; v < nVerts; ++v)
                for (uint32_t sid : ctx.rootOwnedStates[v])
                    if (sid < ctx.numTrackedStates) stateOwner[sid] = part[v];
        }

        for (uint32_t op = 0; op < members_.size(); ++op) {
            const uint64_t m = members_[op];
            if (!m) continue;
            const uint32_t ui = op < opToUnitIdx.size() ? opToUnitIdx[op] : none;
            const uint64_t sc = op < statCost.size() ? statCost[op] : 1u;
            const uint32_t rsid = trackExports ? ctx.opReadState[op] : none;
            for (uint64_t bits = m; bits; bits &= bits - 1) {
                const auto c = static_cast<uint32_t>(std::countr_zero(bits));
                ++totalActiveOps;
                statLoad[c] += sc;
                if (ui != none) scenTbl.updateIsland(ui, c, true, scT, wlT);
                if (rsid != none) {
                    if (readerRefs[static_cast<std::size_t>(rsid) * p + c]++ == 0)
                        readerMask[rsid] |= (uint64_t{1} << c);
                }
            }
        }
        if (trackExports) {
            for (std::size_t s = 0; s < ctx.numTrackedStates; ++s) {
                const uint64_t rem = readerMask[s] & ~(uint64_t{1} << stateOwner[s]);
                changeTraffic(traffic, static_cast<uint32_t>(s), stateOwner[s], 0, stateOwner[s], rem);
            }
        }

        const uint64_t initActiveOps = std::max<uint64_t>(1, totalActiveOps);
        const int64_t initExports = traffic.exports;
        const int64_t initRemoteBits = traffic.remoteBits;
        const double initP2Score = traffic.p2;
        const double initP3Score = traffic.p3;
        const auto initPeak = traffic.peak();
        double initAvgBlend = 0.0;
        for (std::size_t c = 0; c < p; ++c) initAvgBlend += wlT[c * 4 + 3];
        initAvgBlend /= double(p);
        const double initMeanP1 = initAvgBlend * invB;
        const double p2RefTicks = std::max(1.0, 0.068 * initMeanP1) * double(ctx.lanesPerIsland);
        const double p3RefTicks = std::max(1.0, 0.285 * initMeanP1) * double(ctx.lanesPerIsland);
        const double p2TickPerUnit = (hasP23Weights && initP2Score > 1.0) ? (p2RefTicks / initP2Score) : 0.0;
        const double p3TickPerUnit = (hasP23Weights && initP3Score > 1.0) ? (p3RefTicks / initP3Score) : 0.0;
        auto phaseDelta = [](double totalDelta, double price, double peakDelta, double initMax,
                             int64_t bytesDelta, int64_t initBytes, double ticks) {
            return 0.45 * totalDelta * price +
                   (initMax > 1.0 ? 0.50 * ticks * peakDelta / initMax : 0.0) +
                   (initBytes > 0 ? 0.05 * ticks * double(bytesDelta) / double(initBytes) : 0.0);
        };
        const uint64_t maxAllowedActiveOps = static_cast<uint64_t>(std::llround(double(initActiveOps) * 1.04));
        const int64_t maxAllowedExports = static_cast<int64_t>(
            std::llround(double(std::max<int64_t>(1, initExports)) * 1.08));
        const int64_t maxAllowedRemoteBits = std::max<int64_t>(
            initRemoteBits + 131072,
            static_cast<int64_t>(std::llround(double(initRemoteBits) * 1.25)));

        auto updateRootMeta = [&](uint32_t root, uint32_t c, bool add) {
            if (useCpAware) {
                const uint32_t b = rootCpBin[root];
                if (add) {
                    if (cpHist[c * 64 + b]++ == 0) cpMask[c] |= (uint64_t{1} << b);
                } else {
                    if (--cpHist[c * 64 + b] == 0) cpMask[c] &= ~(uint64_t{1} << b);
                }
                if (root < ctx.rootWriterMass.size() && ctx.rootWriterMass[root] > 0.0) {
                    const double fm = ctx.rootWriterMass[root];
                    if (add) {
                        fixedMass[c] += fm;
                        fixedSqMass[c] += fm * fm;
                    } else {
                        fixedMass[c] = std::max(0.0, fixedMass[c] - fm);
                        fixedSqMass[c] = std::max(0.0, fixedSqMass[c] - fm * fm);
                    }
                }
            }
            if (trackExports && add) {
                for (uint32_t sid : ctx.rootOwnedStates[root]) {
                    if (sid >= ctx.numTrackedStates) continue;
                    const uint64_t oldRem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    const uint64_t newRem = readerMask[sid] & ~(uint64_t{1} << c);
                    changeTraffic(traffic, sid, stateOwner[sid], oldRem, c, newRem);
                    stateOwner[sid] = c;
                }
            }
        };

        auto updateScen = [&](uint32_t root, uint32_t c, bool add) {
            updateRootMeta(root, c, add);
            auto& refs = users_[c];
            work_ = roots_[root];
            while (!work_.empty()) {
                const auto op = work_.back();
                work_.pop_back();
                if (add ? refs[op]++ != 0 : --refs[op] != 0) continue;
                members_[op] ^= uint64_t{1} << c;
                const uint64_t sc = op < statCost.size() ? statCost[op] : 1u;
                const uint32_t ui = op < opToUnitIdx.size() ? opToUnitIdx[op] : none;
                if (add) {
                    ++totalActiveOps;
                    load[c] += cost_[op];
                    statLoad[c] += sc;
                } else {
                    --totalActiveOps;
                    load[c] -= cost_[op];
                    statLoad[c] -= sc;
                }
                if (ui != none) scenTbl.updateIsland(ui, c, add, scT, wlT);
                if (trackExports && ctx.opReadState[op] != none) {
                    const uint32_t sid = ctx.opReadState[op];
                    const uint64_t oldRem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    auto& rref = readerRefs[static_cast<std::size_t>(sid) * p + c];
                    if (add) {
                        if (rref++ == 0) readerMask[sid] |= (uint64_t{1} << c);
                    } else {
                        if (--rref == 0) readerMask[sid] &= ~(uint64_t{1} << c);
                    }
                    const uint64_t newRem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    changeTraffic(traffic, sid, stateOwner[sid], oldRem, stateOwner[sid], newRem);
                }
                work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
            }
        };

        // Top-3 island indices per scenario k for O(K) trial objective evaluation (vs O(p*K) full scan).
        std::vector<std::array<uint32_t, 3>> top3(K);
        auto refreshTop3 = [&]() {
            for (std::size_t k = 0; k < K; ++k) {
                std::array<uint32_t, 3> bestIdx{0, none, none};
                std::array<double, 3> bestVal{-1.0, -1.0, -1.0};
                for (uint32_t c = 0; c < p; ++c) {
                    const double v = scT[c * K + k];
                    if (v > bestVal[0]) {
                        bestVal[2] = bestVal[1]; bestIdx[2] = bestIdx[1];
                        bestVal[1] = bestVal[0]; bestIdx[1] = bestIdx[0];
                        bestVal[0] = v; bestIdx[0] = c;
                    } else if (v > bestVal[1]) {
                        bestVal[2] = bestVal[1]; bestIdx[2] = bestIdx[1];
                        bestVal[1] = v; bestIdx[1] = c;
                    } else if (v > bestVal[2]) {
                        bestVal[2] = v; bestIdx[2] = c;
                    }
                }
                top3[k] = bestIdx;
            }
        };
        auto refreshTop3Pair = [&](uint32_t src, uint32_t best) {
            for (std::size_t k = 0; k < K; ++k) {
                auto& t = top3[k];
                const bool touched = (t[0] == src || t[1] == src || t[2] == src ||
                                      scT[best * K + k] > scT[t[2] != none ? t[2] * K + k : t[0] * K + k]);
                if (touched) {
                    std::array<uint32_t, 3> bIdx{0, none, none};
                    std::array<double, 3> bVal{-1.0, -1.0, -1.0};
                    for (uint32_t c = 0; c < p; ++c) {
                        const double val = scT[c * K + k];
                        if (val > bVal[0]) {
                            bVal[2] = bVal[1]; bIdx[2] = bIdx[1];
                            bVal[1] = bVal[0]; bIdx[1] = bIdx[0];
                            bVal[0] = val; bIdx[0] = c;
                        } else if (val > bVal[1]) {
                            bVal[2] = bVal[1]; bIdx[2] = bIdx[1];
                            bVal[1] = val; bIdx[1] = c;
                        } else if (val > bVal[2]) {
                            bVal[2] = val; bIdx[2] = c;
                        }
                    }
                    t = bIdx;
                }
            }
        };

        auto evalPairFast = [&](uint32_t cA, uint32_t cB, double cpA, double cpB,
                                double penExtra) -> double {
            // Compute E[max_c T_c(k)] in O(K) using cached top3 for unaffected islands.
            double emax = 0.0;
            const double floorA = useCpAware ? (cpA * double(ctx.lanesPerIsland) * 0.25) : 0.0;
            const double floorB = useCpAware ? (cpB * double(ctx.lanesPerIsland) * 0.25) : 0.0;
            for (std::size_t k = 0; k < K; ++k) {
                double mx = std::max(scT[cA * K + k], floorA);
                if (cB != none) mx = std::max(mx, std::max(scT[cB * K + k], floorB));
                for (uint32_t idx : top3[k]) {
                    if (idx == none || idx == cA || idx == cB) continue;
                    mx = std::max(mx, scT[idx * K + k]);
                    break;
                }
                emax += scenTbl.scenarioWeight[k] * mx;
            }
            double obj = emax;
            for (std::size_t w = 0; w < nWl; ++w) {
                double sumW = 0.0, maxW = 0.0;
                for (std::size_t c = 0; c < p; ++c) {
                    const double v = wlT[c * 4 + w];
                    sumW += v;
                    if (v > maxW) maxW = v;
                }
                const double meanW = sumW / double(p);
                const double ratio = meanW > 1e-6 ? (maxW / meanW) : 1.0;
                const double excess = std::max(0.0, ratio - 1.015);
                obj += excess * maxW * 0.85 * std::max(0.1, scenTbl.workloadWeights[w]);
            }
            return obj + penExtra;
        };

        auto fixedPenalty = [&](uint32_t c, double addFm) -> double {
            if (!useCpAware) return 0.0;
            const double fm = fixedMass[c] + addFm;
            if (fm <= 1e-6) return 0.0;
            const double fsq = fixedSqMass[c] + addFm * addFm;
            return 0.06 * std::sqrt(std::max(0.0, fsq));
        };

        Indices order(nVerts);
        std::iota(order.begin(), order.end(), 0);
        std::ranges::stable_sort(order, std::greater{}, [&](auto v) { return h.nodeWeights[v]; });
        const auto inc = incident(h);
        Indices pins(h.edges.size() * p);
        for (auto v : order)
            for (auto e : inc[v]) ++pins[e * p + part[v]];

        Indices seen(cost_.size());
        uint32_t stamp = 0;
        std::vector<Indices> deltaOps(p);
        std::vector<uint32_t> deltaOpsCnt(p);
        std::vector<uint64_t> deltaStat(p);
        std::vector<double> deltaLive(p);
        std::vector<uint32_t> sidReadStamp(trackExports ? ctx.numTrackedStates : 0, 0u);
        std::vector<uint32_t> sidOwnedStamp(trackExports ? ctx.numTrackedStates : 0, 0u);
        std::vector<Indices> dstReadSids(p);
        Indices touchedSids;
        uint32_t sidStamp = 0;

        auto tryMoveGroup = [&](std::span<const uint32_t> group, double repFactor, double statMult,
                                double avgBlend, double meanExportCost, bool colocMode,
                                bool* trySiblings = nullptr) -> bool {
            if (group.empty()) return false;
            const uint32_t src = part[group.front()];
            double grpFm = 0.0, grpCp = 0.0;
            for (uint32_t v : group) {
                if (part[v] != src) return false;
                if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) return false;
                if (useCpAware) {
                    if (v < ctx.rootWriterMass.size()) grpFm += ctx.rootWriterMass[v];
                    grpCp = std::max(grpCp, ctx.rootCpVal[v]);
                }
            }

            const double srcCpBefore = cpProxyOf(src);
            const int64_t expBeforeRemove = traffic.exports;
            const double p2BeforeRemove = traffic.p2;
            const double p3BeforeRemove = traffic.p3;
            const auto peakBefore = traffic.peak();
            const uint64_t opsBeforeRemove = totalActiveOps;
            const double basePen = fixedPenalty(src, 0.0) +
                ((trackExports && !hasP23Weights) ? double(expBeforeRemove) * meanExportCost : 0.0);
            const double baseObj = evalPairFast(src, none, srcCpBefore, 0.0, basePen);
            const double beforeSrcBlend = wlT[src * 4 + 3];
            const uint64_t totalStat = std::accumulate(statLoad.begin(), statLoad.end(), uint64_t{});
            const double avgStat = double(totalStat) / double(p);
            const uint64_t statCap = static_cast<uint64_t>(std::max(avgStat * statMult, double(totalStat) * 0.24));

            for (uint32_t v : group) updateScen(v, src, false);
            const double srcCpAfter = cpProxyOf(src);
            const double removedLive = beforeSrcBlend - wlT[src * 4 + 3];
            const uint64_t removedOps = opsBeforeRemove - totalActiveOps;
            uint32_t best = src;
            double bestObj = baseObj;

            if (colocMode || removedLive > 1e-6) {
                std::array<uint32_t, 3> light{none, none, none};
                const double dstCeil = colocMode
                    ? std::max(avgBlend * 1.04, beforeSrcBlend * 0.94)
                    : avgBlend * 1.04;
                for (uint32_t dst = 0; dst < p; ++dst) {
                    if (dst == src || wlT[dst * 4 + 3] >= dstCeil) continue;
                    for (int j = 0; j < 3; ++j) {
                        if (light[j] == none || wlT[dst * 4 + 3] < wlT[light[j] * 4 + 3]) {
                            for (int k = 2; k > j; --k) light[k] = light[k - 1];
                            light[j] = dst;
                            break;
                        }
                    }
                }
                uint64_t candidates = 0;
                for (auto d : light) if (d != none) candidates |= uint64_t{1} << d;
                const double nbrCeil = colocMode ? dstCeil : avgBlend * 1.02;
                for (uint32_t dst = 0; dst < p; ++dst) {
                    if (dst == src || wlT[dst * 4 + 3] >= nbrCeil) continue;
                    bool linked = false;
                    for (uint32_t v : group) {
                        if (std::ranges::any_of(inc[v], [&](auto e) { return pins[e * p + dst]; })) {
                            linked = true;
                            break;
                        }
                    }
                    if (linked) candidates |= uint64_t{1} << dst;
                }

                if (candidates) {
                    if (!++stamp) {
                        std::ranges::fill(seen, 0);
                        ++stamp;
                    }
                    for (uint64_t bits = candidates; bits; bits &= bits - 1) {
                        const auto dst = std::countr_zero(bits);
                        deltaOps[dst].clear();
                        dstReadSids[dst].clear();
                        deltaOpsCnt[dst] = 0;
                        deltaStat[dst] = 0;
                        deltaLive[dst] = 0.0;
                    }
                    uint64_t activeCand = candidates;
                    work_.clear();
                    for (uint32_t v : group)
                        work_.insert(work_.end(), roots_[v].begin(), roots_[v].end());
                    while (activeCand && !work_.empty()) {
                        const auto op = work_.back();
                        work_.pop_back();
                        auto missing = activeCand & ~members_[op];
                        if (!missing || seen[op] == stamp) continue;
                        seen[op] = stamp;
                        const uint64_t sc = op < statCost.size() ? statCost[op] : 1u;
                        const uint32_t ui = op < opToUnitIdx.size() ? opToUnitIdx[op] : none;
                        const double lv = ui != none ? scenTbl.estimatedLiveCost(ui) : 0.0;
                        const uint32_t rsid = trackExports ? ctx.opReadState[op] : none;
                        for (; missing; missing &= missing - 1) {
                            const auto dst = std::countr_zero(missing);
                            ++deltaOpsCnt[dst];
                            deltaStat[dst] += sc;
                            deltaLive[dst] += lv;
                            if (statLoad[dst] + deltaStat[dst] > statCap) {
                                activeCand &= ~(uint64_t{1} << dst);
                                continue;
                            }
                            if (ui != none) deltaOps[dst].push_back(ui);
                            if (rsid != none) dstReadSids[dst].push_back(rsid);
                        }
                        work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
                    }
                    const double repLimit = std::max(removedLive * repFactor, colocMode ? avgBlend * 0.004 : 0.0);
                    for (uint64_t bits = activeCand; bits; bits &= bits - 1) {
                        const auto dst = std::countr_zero(bits);
                        if (deltaLive[dst] > repLimit) {
                            if (trySiblings) *trySiblings = true;
                            continue;
                        }
                        const int64_t netNewClones =
                            static_cast<int64_t>(deltaOpsCnt[dst]) - static_cast<int64_t>(removedOps);
                        if (static_cast<int64_t>(opsBeforeRemove) + netNewClones >
                            static_cast<int64_t>(maxAllowedActiveOps)) {
                            continue;
                        }

                        trial = traffic;
                        bool violatesHeavyArrayGuard = false;
                        if (trackExports) {
                            if (!++sidStamp) {
                                std::ranges::fill(sidReadStamp, 0u);
                                std::ranges::fill(sidOwnedStamp, 0u);
                                ++sidStamp;
                            }
                            touchedSids.clear();
                            for (uint32_t sid : dstReadSids[dst]) {
                                if (sidReadStamp[sid] != sidStamp) {
                                    sidReadStamp[sid] = sidStamp;
                                    touchedSids.push_back(sid);
                                }
                            }
                            for (uint32_t v : group) {
                                for (uint32_t sid : ctx.rootOwnedStates[v]) {
                                    if (sid >= ctx.numTrackedStates) continue;
                                    if (sidOwnedStamp[sid] != sidStamp) {
                                        sidOwnedStamp[sid] = sidStamp;
                                        if (sidReadStamp[sid] != sidStamp) touchedSids.push_back(sid);
                                    }
                                }
                            }
                            for (uint32_t sid : touchedSids) {
                                const uint32_t oldOwn = stateOwner[sid];
                                const uint64_t oldMask = readerMask[sid];
                                const uint64_t oldRem = oldMask & ~(uint64_t{1} << oldOwn);
                                const uint64_t newMask = oldMask |
                                    (sidReadStamp[sid] == sidStamp ? (uint64_t{1} << dst) : 0ull);
                                const uint32_t newOwn = (sidOwnedStamp[sid] == sidStamp) ? dst : oldOwn;
                                const uint64_t newRem = newMask & ~(uint64_t{1} << newOwn);
                                if (hasNoNewExp && ctx.stateNoNewExport[sid] && oldRem == 0ull && newRem != 0ull) {
                                    violatesHeavyArrayGuard = true;
                                    break;
                                }
                                changeTraffic(trial, sid, oldOwn, oldRem, newOwn, newRem);
                            }
                        }
                        if (violatesHeavyArrayGuard) continue;
                        if (trial.exports > maxAllowedExports ||
                            (hasBitWidth && trial.remoteBits > maxAllowedRemoteBits)) {
                            continue;
                        }

                        const auto peak = trial.peak();
                        const double p23Delta = hasP23Weights
                            ? (phaseDelta(trial.p2 - p2BeforeRemove, p2TickPerUnit, peak.p2 - peakBefore.p2,
                                          initPeak.p2, peak.exportBytes - peakBefore.exportBytes,
                                          initPeak.exportBytes, p2RefTicks) +
                               phaseDelta(trial.p3 - p3BeforeRemove, p3TickPerUnit, peak.p3 - peakBefore.p3,
                                          initPeak.p3, peak.readBytes - peakBefore.readBytes,
                                          initPeak.readBytes, p3RefTicks))
                            : (trackExports ? double(trial.exports) * meanExportCost : 0.0);
                        if (colocMode && (!hasP23Weights || p23Delta >= -1e-3)) continue;

                        for (auto ui : deltaOps[dst]) scenTbl.updateIsland(ui, dst, true, scT, wlT);
                        const double newDstBlend = wlT[dst * 4 + 3];
                        const bool dstOver = colocMode &&
                            newDstBlend > std::max(avgBlend * 1.045, beforeSrcBlend * 0.96);
                        double candObj = bestObj;
                        if (!dstOver) {
                            const double dstCpAfter = std::max(cpProxyOf(dst), grpCp);
                            const double candPen = fixedPenalty(src, 0.0) + fixedPenalty(dst, grpFm) -
                                                   fixedPenalty(dst, 0.0) + p23Delta;
                            const double extraLive = std::max(0.0, deltaLive[dst] - removedLive);
                            candObj = evalPairFast(src, dst, srcCpAfter, dstCpAfter,
                                                   candPen + 0.04 * extraLive);
                        }
                        for (auto ui : deltaOps[dst]) scenTbl.updateIsland(ui, dst, false, scT, wlT);
                        if (!dstOver && candObj + 1e-6 < bestObj) {
                            bestObj = candObj;
                            best = dst;
                        }
                    }
                }
            } else if (trySiblings) {
                *trySiblings = true;
            }

            if (best != src) {
                for (uint32_t v : group) {
                    for (auto e : inc[v]) {
                        --pins[e * p + src];
                        ++pins[e * p + best];
                    }
                    part[v] = best;
                    updateScen(v, best, true);
                }
                refreshTop3Pair(src, best);
                return true;
            }
            for (uint32_t v : group) updateScen(v, src, true);
            return false;
        };

        auto prefixAtDepth = [](const std::string& sym, unsigned depth) -> std::string_view {
            std::string_view sv(sym);
            if (sv.starts_with("@OP:")) sv.remove_prefix(4);
            else if (sv.starts_with("@VAL:")) sv.remove_prefix(5);
            std::size_t pos = 0;
            for (unsigned d = 0; d < depth; ++d) {
                const auto next = sv.find('$', pos);
                if (next == std::string_view::npos) return sv;
                pos = next + 1;
            }
            return sv.substr(0, pos > 0 ? pos - 1 : 0);
        };

        const std::size_t maxModVerts =
            std::max<std::size_t>(16u, std::max((nVerts * 30u) / 1000u, nVerts / (2 * p)));
        Indices edgeHits(h.edges.size(), 0u);
        std::vector<uint8_t> inCluster(nVerts, 0u);
        auto tryClosure = [&](const Indices& seed, double repFactor, double statMult,
                              double avgBlend, double meanExportCost) {
            const uint32_t src = part[seed.front()];
            if (seed.size() >= maxModVerts) return false;
            Indices edges, cluster = seed;
            for (uint32_t v : seed) {
                inCluster[v] = 1;
                for (auto e : inc[v])
                    if (++edgeHits[e] == 1) edges.push_back(e);
            }
            std::vector<std::pair<double, uint32_t>> ranked;
            for (auto e : edges) {
                const auto missing = pins[e * p + src] - edgeHits[e];
                edgeHits[e] = 0;
                if (!missing || seed.size() + missing > maxModVerts) continue;
                ranked.emplace_back(double(h.edges[e].weight) / missing, e);
            }
            std::ranges::sort(ranked, std::greater{});
            bool moved = false;
            std::size_t next = 0;
            const auto largeGrowth = std::max<std::size_t>(128, seed.size());
            for (auto growth : {std::max<std::size_t>(8, seed.size() / 4), largeGrowth}) {
                const auto cap = std::min(maxModVerts, seed.size() + growth);
                const auto prior = cluster.size();
                while (next < ranked.size() && cluster.size() < cap) {
                    const auto& nodes = h.edges[ranked[next].second].nodes;
                    std::size_t extra = 0;
                    bool locked = false;
                    for (auto v : nodes) {
                        if (part[v] != src || inCluster[v]) continue;
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) { locked = true; break; }
                        ++extra;
                    }
                    if (!locked && cluster.size() + extra > cap && growth < largeGrowth) break;
                    ++next;
                    if (locked || cluster.size() + extra > cap) continue;
                    for (auto v : nodes) {
                        if (part[v] != src || inCluster[v]) continue;
                        cluster.push_back(v);
                        inCluster[v] = 1;
                    }
                }
                if (cluster.size() == prior) continue;
                if (tryMoveGroup(cluster, repFactor, statMult, avgBlend, meanExportCost, false)) {
                    moved = true;
                    break;
                }
            }
            for (auto v : cluster) inCluster[v] = 0;
            return moved;
        };

        for (unsigned pass = 0; pass < 8; ++pass) {
            const auto met0 = scenTbl.evaluateIslands(p, scT, wlT);
            double maxWlRatio = 1.0;
            for (std::size_t w = 0; w < nWl; ++w)
                maxWlRatio = std::max(maxWlRatio, met0.workloadMaxOverMean[w]);
            if (maxWlRatio <= 1.03 && met0.stragglerAmplification <= 1.05) break;

            double avgBlend = 0.0;
            std::array<double, 4> avgWl{};
            for (std::size_t c = 0; c < p; ++c) {
                avgBlend += wlT[c * 4 + 3];
                for (std::size_t w = 0; w < nWl; ++w) avgWl[w] += wlT[c * 4 + w];
            }
            avgBlend /= double(p);
            for (std::size_t w = 0; w < nWl; ++w) avgWl[w] /= double(p);
            if (avgBlend <= 1e-6) break;
            const double meanExportCost = 0.0015 * avgBlend * invB;
            const double repFactor = pass < 2 ? 1.25 : (pass < 4 ? 1.45 : 1.75);
            const double statMult = pass < 3 ? 1.45 : 1.75;

            refreshTop3();

            std::vector<uint32_t> stragHits(p, 0);
            for (std::size_t k = 0; k < K; ++k)
                ++stragHits[top3[k][0]];
            auto isOverloaded = [&](uint32_t src) {
                if (wlT[src * 4 + 3] > avgBlend * 1.015 || stragHits[src] * p > K * 11 / 10)
                    return true;
                for (std::size_t w = 0; w < nWl; ++w)
                    if (wlT[src * 4 + w] > avgWl[w] * 1.04) return true;
                return false;
            };

            std::size_t moved = 0;
            // Phase B1: Coherent sub-module + shared-cone closure moves on early passes.
            if (pass < 2 && ctx.vertexSymbol.size() == nVerts) {
                std::size_t closureBudget = 128;
                for (const unsigned depth : {8u, 7u, 9u}) {
                    std::unordered_map<std::string, Indices> modGroups;
                    for (uint32_t v = 0; v < nVerts; ++v) {
                        if (!isOverloaded(part[v])) continue;
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) continue;
                        if (ctx.vertexSymbol[v].empty()) continue;
                        const auto pfx = prefixAtDepth(ctx.vertexSymbol[v], depth);
                        if (pfx.empty()) continue;
                        modGroups[std::to_string(part[v]) + "|" + std::string(pfx)].push_back(v);
                    }
                    std::vector<std::pair<uint64_t, Indices>> rankedMods;
                    for (auto& [k, verts] : modGroups) {
                        if (verts.size() < 2 || verts.size() > maxModVerts) continue;
                        uint64_t w = 0;
                        for (uint32_t v : verts) w += h.nodeWeights[v];
                        if (w > 0) rankedMods.emplace_back(w, std::move(verts));
                    }
                    std::ranges::stable_sort(rankedMods, std::greater{}, [](const auto& kv) { return kv.first; });
                    std::size_t triedMods = 0;
                    for (const auto& [w, verts] : rankedMods) {
                        (void)w;
                        if (triedMods++ >= 96) break;
                        if (!isOverloaded(part[verts.front()])) continue;
                        bool trySiblings = false;
                        bool ok = tryMoveGroup(verts, repFactor, statMult, avgBlend, meanExportCost, false, &trySiblings);
                        if (!ok && trySiblings && closureBudget > 0) {
                            --closureBudget;
                            ok = tryClosure(verts, repFactor, statMult, avgBlend, meanExportCost);
                        }
                        if (ok) ++moved;
                    }
                }
            }

            // Phase A: Single-vertex moves.
            for (auto v : order) {
                if (!isOverloaded(part[v])) continue;
                const uint32_t one[1] = {v};
                if (tryMoveGroup(one, repFactor, statMult, avgBlend, meanExportCost, false))
                    ++moved;
            }

            // Phase B: Sibling-cone private hyperedge micro-cluster moves (2..32 pins on overloaded island).
            if (pass >= 1) {
                std::vector<std::pair<uint64_t, uint32_t>> candEdges;
                for (uint32_t e = 0; e < h.edges.size(); ++e) {
                    const auto& en = h.edges[e].nodes;
                    if (en.size() < 2 || en.size() > 32) continue;
                    const uint32_t c0 = part[en.front()];
                    if (!isOverloaded(c0) || pins[e * p + c0] != en.size()) continue;
                    uint64_t w = 0;
                    bool hasPinned = false;
                    for (uint32_t v : en) {
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) { hasPinned = true; break; }
                        w += h.nodeWeights[v];
                    }
                    if (!hasPinned && w > 0) candEdges.emplace_back(w, e);
                }
                std::ranges::stable_sort(candEdges, std::greater{}, [](const auto& kv) { return kv.first; });
                std::size_t triedClus = 0;
                for (const auto& [w, e] : candEdges) {
                    (void)w;
                    if (triedClus++ >= 128) break;
                    if (!isOverloaded(part[h.edges[e].nodes.front()])) continue;
                    if (tryMoveGroup(h.edges[e].nodes, repFactor, statMult, avgBlend, meanExportCost, false))
                        ++moved;
                }
            }
            if (moved == 0) break;
        }

        // Phase C (Wave 14/15A): Hot-Export Pull-Back / Shadow-Traffic Co-Location Pass.
        if (hasP23Weights) {
            double avgBlend = 0.0;
            for (std::size_t c = 0; c < p; ++c) avgBlend += wlT[c * 4 + 3];
            avgBlend /= double(p);
            if (avgBlend > 1e-6) {
                refreshTop3();
                const double meanExportCost = 0.0015 * avgBlend * invB;
                std::size_t colocVerts = 0;
                const std::size_t kColocMaxVerts = std::max<std::size_t>(16u, (nVerts * 27u) / 1000u);
                std::vector<double> consumerHotScore(nVerts, 0.0);

                if (!ctx.topoOps.empty()) {
                    struct HotRemote {
                        double score;
                        uint32_t sid;
                        uint32_t remIsl;
                    };
                    std::vector<HotRemote> hotPairs;
                    for (uint32_t sid = 0; sid < ctx.numTrackedStates; ++sid) {
                        const uint64_t rem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                        if (rem == 0ull) continue;
                        const double perRemScore = ctx.stateP3Weight[sid] * p3TickPerUnit;
                        if (perRemScore < 0.5) continue;
                        for (uint64_t bits = rem; bits; bits &= bits - 1) {
                            const auto c = static_cast<uint32_t>(std::countr_zero(bits));
                            hotPairs.push_back({perRemScore, sid, c});
                        }
                    }
                    std::ranges::stable_sort(hotPairs, std::greater{}, &HotRemote::score);
                    if (hotPairs.size() > 64) hotPairs.resize(64);
                    if (!hotPairs.empty()) {
                        std::vector<uint64_t> sidToHotMask(ctx.numTrackedStates, 0ull);
                        for (std::size_t b = 0; b < hotPairs.size(); ++b)
                            sidToHotMask[hotPairs[b].sid] |= (uint64_t{1} << b);
                        std::vector<uint64_t> opHotMask(members_.size(), 0ull);
                        for (uint32_t op : ctx.topoOps) {
                            if (op >= members_.size()) continue;
                            uint64_t m = 0ull;
                            const uint32_t sid = ctx.opReadState[op];
                            if (sid != none && sidToHotMask[sid] != 0ull) {
                                for (uint64_t bits = sidToHotMask[sid]; bits; bits &= bits - 1) {
                                    const auto b = static_cast<std::size_t>(std::countr_zero(bits));
                                    if (members_[op] & (uint64_t{1} << hotPairs[b].remIsl))
                                        m |= (uint64_t{1} << b);
                                }
                            }
                            for (uint32_t d : inputs_[op]) m |= opHotMask[d];
                            opHotMask[op] = m;
                        }
                        std::vector<Indices> consumers(hotPairs.size());
                        for (uint32_t v = 0; v < nVerts; ++v) {
                            uint64_t vm = 0ull;
                            for (uint32_t r : roots_[v])
                                if (r < opHotMask.size()) vm |= opHotMask[r];
                            if (!vm) continue;
                            const uint32_t pv = part[v];
                            for (uint64_t bits = vm; bits; bits &= bits - 1) {
                                const auto b = static_cast<std::size_t>(std::countr_zero(bits));
                                if (hotPairs[b].remIsl == pv) consumers[b].push_back(v);
                            }
                        }
                        for (std::size_t b = 0; b < consumers.size(); ++b) {
                            const auto& readers = consumers[b];
                            if (readers.empty()) continue;
                            for (auto v : readers) {
                                if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) continue;
                                consumerHotScore[v] += hotPairs[b].score / double(readers.size());
                            }
                            if (readers.size() > 1 && readers.size() <= maxModVerts &&
                                colocVerts + readers.size() <= kColocMaxVerts) {
                                if (tryMoveGroup(readers, 1.80, 1.80, avgBlend, meanExportCost, true))
                                    colocVerts += readers.size();
                            }
                        }
                    }
                }

                auto hotScoreOf = [&](uint32_t v) -> double {
                    if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) return 0.0;
                    double hs = consumerHotScore[v];
                    for (uint32_t sid : ctx.rootOwnedStates[v]) {
                        if (sid >= ctx.numTrackedStates) continue;
                        const uint64_t rem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                        if (rem == 0ull) continue;
                        hs += ctx.stateP2Weight[sid] * p2TickPerUnit +
                              double(std::popcount(rem)) * ctx.stateP3Weight[sid] * p3TickPerUnit;
                    }
                    return hs;
                };

                // Phase C1: Sibling-cone private hyperedge pull-back (2..32 pins).
                if (colocVerts < kColocMaxVerts) {
                    std::vector<std::pair<double, uint32_t>> candEdges;
                    for (uint32_t e = 0; e < h.edges.size(); ++e) {
                        const auto& en = h.edges[e].nodes;
                        if (en.size() < 2 || en.size() > 32) continue;
                        const uint32_t c0 = part[en.front()];
                        if (pins[e * p + c0] != en.size()) continue;
                        double hs = 0.0;
                        bool hasPinned = false;
                        for (uint32_t v : en) {
                            if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) { hasPinned = true; break; }
                            hs += hotScoreOf(v);
                        }
                        if (!hasPinned && hs >= 1.5) candEdges.emplace_back(hs, e);
                    }
                    std::ranges::stable_sort(candEdges, std::greater{}, [](const auto& kv) { return kv.first; });
                    std::size_t triedEdges = 0;
                    for (const auto& [hs, e] : candEdges) {
                        (void)hs;
                        if (colocVerts >= kColocMaxVerts || triedEdges++ >= 256) break;
                        const auto& en = h.edges[e].nodes;
                        if (colocVerts + en.size() <= kColocMaxVerts &&
                            tryMoveGroup(en, 1.80, 1.80, avgBlend, meanExportCost, true))
                            colocVerts += en.size();
                    }
                }

                // Phase C2: Single-vertex hot-export pull-back.
                if (colocVerts < kColocMaxVerts) {
                    std::vector<std::pair<double, uint32_t>> hotExpVerts;
                    for (uint32_t v = 0; v < nVerts; ++v) {
                        const double hs = hotScoreOf(v);
                        if (hs > 0.0) hotExpVerts.emplace_back(hs, v);
                    }
                    std::ranges::stable_sort(hotExpVerts, std::greater{}, [](const auto& kv) { return kv.first; });
                    std::size_t triedColoc = 0;
                    for (const auto& [hs, v] : hotExpVerts) {
                        (void)hs;
                        if (colocVerts >= kColocMaxVerts || triedColoc++ >= 1500) break;
                        const uint32_t one[1] = {v};
                        if (tryMoveGroup(one, 1.65, 1.80, avgBlend, meanExportCost, true))
                            ++colocVerts;
                    }
                }
            }
        }
    }

    static constexpr std::size_t kMaxWarmWorkloads = 8;

    struct WarmStartContext {
        uint32_t lanesPerIsland = 8;
        std::size_t baseUnitCount = 1;
        std::size_t numWorkloads = 1;
        std::array<double, kMaxWarmWorkloads> wlWeights{1.0, 0, 0, 0, 0, 0, 0, 0};
        std::vector<std::array<double, kMaxWarmWorkloads>> islP1;      // [p][W] measured p1_max per island
        std::vector<std::array<double, kMaxWarmWorkloads>> islSum;     // [p][W] measured task_sum per island
        std::vector<std::array<double, kMaxWarmWorkloads>> vertexTick; // [numVerts][W] attributed ticks per vertex
        std::vector<std::string> vertexSymbol;
        std::span<const uint8_t> pinnedVertex;
        std::span<const uint32_t> opReadState;
        std::span<const std::vector<uint32_t>> rootOwnedStates;
        std::span<const uint64_t> stateBitWidth;
        std::span<const uint64_t> stateBytes;
        std::span<const double> stateP2Weight;
        std::span<const double> stateP3Weight;
        std::span<const uint8_t> stateNoNewExport;
        std::span<const uint32_t> topoOps;
        std::size_t numTrackedStates = 0;
        double maxOpRepGrowth = 0.015;
        double maxExportGrowth = 0.025;
        double maxRemoteBitsGrowth = 0.20;
        double targetRatio = 1.06;
        std::size_t maxMovedVertices = 8000;
        bool maxOpRepGrowthExplicit = false;
        bool maxExportGrowthExplicit = false;
        bool maxRemoteBitsGrowthExplicit = false;
        bool maxMovedVerticesExplicit = false;
        bool allowExportColoc = true;
    };

    struct WarmResult {
        double ratio;
        uint64_t activeOps;
        int64_t exports, remoteBits;
        std::array<char, 512> summary{};
    };

    void refineWarmStart(Indices& part, const HyperGraph& h,
                         const guide::RepCutScenarioTable* scenTbl,
                         const Indices& opToUnitIdx, const Indices& statCost,
                         const WarmStartContext& ctx, std::span<const double> initBlendP1) {
        if (load.size() <= 1 || part.empty() || (ctx.maxMovedVerticesExplicit && ctx.maxMovedVertices == 0)) return;
        // Run both searches from the measured assignment. Replaying only
        // changed roots restores exact closure counts without a second DAG.
        Indices saved = part;
        auto swapAssignment = [&] {
            for (uint32_t v = 0; v < part.size(); ++v) {
                if (part[v] == saved[v]) continue;
                update(v, part[v], false);
                update(v, saved[v], true);
                std::swap(part[v], saved[v]);
            }
        };
        const auto base = refineWarmStartPass(part, h, scenTbl, opToUnitIdx, statCost, ctx, initBlendP1, false);
        const double mean = std::accumulate(initBlendP1.begin(), initBlendP1.end(), 0.0) / double(load.size());
        if (std::ranges::max(initBlendP1) <= ctx.targetRatio * mean) {
            std::fputs(base.summary.data(), stderr);
            return;
        }
        swapAssignment();
        const auto refined = refineWarmStartPass(part, h, scenTbl, opToUnitIdx, statCost, ctx, initBlendP1, true);
        // Once the original search meets the target, don't trade additional
        // replication or traffic for a lower predicted ratio.
        const bool moreCostly = refined.activeOps > base.activeOps || refined.exports > base.exports ||
                                refined.remoteBits > base.remoteBits;
        const bool keepBase = refined.ratio >= base.ratio || (base.ratio <= ctx.targetRatio && moreCostly);
        if (keepBase) swapAssignment();
        if (core::generationFlag("mtask-debug"))
            std::fprintf(stderr, "[mtask-dbg-warmstart] base=%.3fx refined=%.3fx selected=%s\n",
                         base.ratio, refined.ratio, keepBase ? "base" : "refined");
        std::fputs((keepBase ? base : refined).summary.data(), stderr);
    }

    WarmResult refineWarmStartPass(Indices& part, const HyperGraph& h,
                                   const guide::RepCutScenarioTable* scenTbl,
                                   const Indices& opToUnitIdx, const Indices& statCost,
                                   const WarmStartContext& ctx, std::span<const double> initBlendP1, bool enhanced) {
        const std::size_t p = load.size();
        const std::size_t nVerts = part.size();
        const std::size_t nWl = std::clamp<std::size_t>(ctx.numWorkloads, 1, kMaxWarmWorkloads);
        const bool hasScen = scenTbl && scenTbl->numScenarios > 0 && !opToUnitIdx.empty();
        const bool trackExports = ctx.numTrackedStates > 0 &&
                                  ctx.opReadState.size() == members_.size() &&
                                  ctx.rootOwnedStates.size() == nVerts &&
                                  ctx.stateBitWidth.size() == ctx.numTrackedStates;
        const bool hasP23Weights = trackExports &&
                                   ctx.stateBytes.size() == ctx.numTrackedStates &&
                                   ctx.stateP2Weight.size() == ctx.numTrackedStates &&
                                   ctx.stateP3Weight.size() == ctx.numTrackedStates;
        const bool hasNoNewExp = trackExports && ctx.stateNoNewExport.size() == ctx.numTrackedStates;

        auto opLiveOf = [&](uint32_t op) -> double {
            if (hasScen && op < opToUnitIdx.size() && opToUnitIdx[op] != none)
                return scenTbl->estimatedLiveCost(opToUnitIdx[op]);
            return op < cost_.size() ? double(cost_[op]) : 1.0;
        };

        std::vector<uint64_t> statLoad(p, 0);
        std::vector<double> initGuideLive(p, 0.0);
        std::vector<uint64_t> initOps(p, 0);
        std::vector<uint32_t> readerRefs;
        std::vector<uint64_t> readerMask;
        std::vector<uint32_t> stateOwner;
        uint64_t totalActiveOps = 0;

        struct IslandTraffic {
            double p2{}, p3{};
            int64_t exportBytes{}, readBytes{};
        };
        struct Traffic {
            std::vector<IslandTraffic> island;
            int64_t exports{}, remoteBits{};
            double p2{}, p3{};

            IslandTraffic peak() const {
                IslandTraffic mx;
                for (const auto& c : island) {
                    mx.p2 = std::max(mx.p2, c.p2);
                    mx.p3 = std::max(mx.p3, c.p3);
                    mx.exportBytes = std::max(mx.exportBytes, c.exportBytes);
                    mx.readBytes = std::max(mx.readBytes, c.readBytes);
                }
                return mx;
            }
        };
        Traffic traffic{std::vector<IslandTraffic>(p)}, trial = traffic;

        auto changeTraffic = [&](Traffic& t, uint32_t sid, uint32_t from, uint64_t oldRem,
                                 uint32_t to, uint64_t newRem) {
            if (from == to && oldRem == newRem) return;
            const int dExp = int(newRem != 0) - int(oldRem != 0);
            const int dRem = std::popcount(newRem) - std::popcount(oldRem);
            t.exports += dExp;
            t.remoteBits += dRem * static_cast<int64_t>(ctx.stateBitWidth[sid]);
            if (!hasP23Weights) return;
            const auto bytes = static_cast<int64_t>(ctx.stateBytes[sid]);
            const double w2 = ctx.stateP2Weight[sid], w3 = ctx.stateP3Weight[sid];
            t.p2 += dExp * w2;
            t.p3 += dRem * w3;
            if (oldRem) {
                t.island[from].p2 -= w2;
                t.island[from].exportBytes -= bytes;
            }
            if (newRem) {
                t.island[to].p2 += w2;
                t.island[to].exportBytes += bytes;
            }
            for (uint64_t diff = oldRem ^ newRem; diff; diff &= diff - 1) {
                const auto c = static_cast<uint32_t>(std::countr_zero(diff));
                const int sign = ((newRem >> c) & 1) ? 1 : -1;
                t.island[c].p3 += sign * w3;
                t.island[c].readBytes += sign * bytes;
            }
        };

        if (trackExports) {
            readerRefs.assign(ctx.numTrackedStates * p, 0u);
            readerMask.assign(ctx.numTrackedStates, 0ull);
            stateOwner.assign(ctx.numTrackedStates, 0u);
            for (std::size_t v = 0; v < nVerts; ++v)
                for (uint32_t sid : ctx.rootOwnedStates[v])
                    if (sid < ctx.numTrackedStates) stateOwner[sid] = part[v];
        }
        for (uint32_t op = 0; op < members_.size(); ++op) {
            const uint64_t m = members_[op];
            if (!m) continue;
            const uint64_t sc = op < statCost.size() ? statCost[op] : 1u;
            const uint32_t rsid = trackExports ? ctx.opReadState[op] : none;
            const double lv = opLiveOf(op);
            for (uint64_t bits = m; bits; bits &= bits - 1) {
                const auto c = static_cast<uint32_t>(std::countr_zero(bits));
                ++totalActiveOps;
                statLoad[c] += sc;
                initGuideLive[c] += lv;
                ++initOps[c];
                if (rsid != none && rsid < ctx.numTrackedStates) {
                    if (readerRefs[static_cast<std::size_t>(rsid) * p + c]++ == 0)
                        readerMask[rsid] |= (uint64_t{1} << c);
                }
            }
        }
        if (trackExports) {
            for (std::size_t s = 0; s < ctx.numTrackedStates; ++s) {
                const uint64_t rem = readerMask[s] & ~(uint64_t{1} << stateOwner[s]);
                changeTraffic(traffic, static_cast<uint32_t>(s), stateOwner[s], 0, stateOwner[s], rem);
            }
        }

        // Build exact apportioned per-vertex guide denominator matching the profiled assignment.
        struct Share { double live{}, ops{}; };
        std::vector<Share> attributed(nVerts);
        if (!ctx.topoOps.empty()) {
            std::vector<Share> perUse(members_.size());
            for (uint32_t c = 0; c < p; ++c) {
                for (uint32_t op : ctx.topoOps) {
                    if (op >= members_.size()) continue;
                    const auto refs = users_[c][op];
                    if (!refs) continue;
                    Share mass{opLiveOf(op), 1.0};
                    for (uint32_t d : inputs_[op]) {
                        mass.live += perUse[d].live;
                        mass.ops += perUse[d].ops;
                    }
                    perUse[op] = {mass.live / refs, mass.ops / refs};
                }
                for (uint32_t v = 0; v < nVerts; ++v) {
                    if (part[v] != c) continue;
                    for (uint32_t r : roots_[v]) {
                        attributed[v].live += perUse[r].live;
                        attributed[v].ops += perUse[r].ops;
                    }
                }
            }
        } else {
            for (uint32_t v = 0; v < nVerts; ++v) {
                for (uint32_t r : roots_[v]) {
                    attributed[v].live += opLiveOf(r);
                    attributed[v].ops += 1.0;
                }
            }
        }

        const uint64_t initActiveOps = totalActiveOps;
        const int64_t initExports = traffic.exports;
        const int64_t initRemoteBits = traffic.remoteBits;
        const double initP2Score = traffic.p2;
        const double initP3Score = traffic.p3;
        const auto initPeak = traffic.peak();
        auto phaseDelta = [](double totalDelta, double price, double peakDelta, double initMax,
                             int64_t bytesDelta, int64_t initBytes, double ticks) {
            return 0.45 * totalDelta * price +
                   (initMax > 1.0 ? 0.50 * ticks * peakDelta / initMax : 0.0) +
                   (initBytes > 0 ? 0.05 * ticks * double(bytesDelta) / double(initBytes) : 0.0);
        };
        const double baseU = double(std::max<std::size_t>(1, ctx.baseUnitCount));

        using WlVec = std::array<double, kMaxWarmWorkloads>;
        std::vector<WlVec> curP1 = ctx.islP1;
        std::vector<WlVec> curSum = ctx.islSum;
        std::vector<WlVec> alpha(p);
        std::vector<WlVec> alphaDst(p);
        std::vector<WlVec> ticksPerGuide(p);
        const double invB = 1.0 / double(std::max<uint32_t>(1u, ctx.lanesPerIsland));
        for (std::size_t c = 0; c < p; ++c) {
            for (std::size_t w = 0; w < nWl; ++w) {
                alpha[c][w] = curSum[c][w] > 1e-6 ? (curP1[c][w] / curSum[c][w]) : invB;
                alphaDst[c][w] = std::max(alpha[c][w], invB);
                ticksPerGuide[c][w] = (initGuideLive[c] > 1e-6) ? (curSum[c][w] / initGuideLive[c]) : 1.0;
            }
        }

        auto blendP1Of = [&](uint32_t c) -> double {
            double s = 0.0;
            for (std::size_t w = 0; w < nWl; ++w) s += ctx.wlWeights[w] * curP1[c][w];
            return s;
        };
        auto ratioOf = [&](const std::vector<WlVec>& p1v) -> double {
            double maxB = 0.0, sumB = 0.0;
            for (uint32_t c = 0; c < p; ++c) {
                double b = 0.0;
                for (std::size_t w = 0; w < nWl; ++w) b += ctx.wlWeights[w] * p1v[c][w];
                maxB = std::max(maxB, b);
                sumB += b;
            }
            const double meanB = sumB / double(p);
            return meanB > 1e-6 ? (maxB / meanB) : 1.0;
        };
        const double initRatio = ratioOf(curP1);
        const double initMeanBlendP1 =
            std::accumulate(initBlendP1.begin(), initBlendP1.end(), 0.0) / double(std::max<std::size_t>(1, p));
        // Scale-invariant p2/p3 phase tick budgets proportional to observed mean island P1.
        const double p2RefTicks = std::max(1.0, 0.068 * initMeanBlendP1);
        const double p3RefTicks = std::max(1.0, 0.285 * initMeanBlendP1);
        const double p2TickPerUnit = (hasP23Weights && initP2Score > 1.0) ? (p2RefTicks / initP2Score) : 0.0;
        const double p3TickPerUnit = (hasP23Weights && initP3Score > 1.0) ? (p3RefTicks / initP3Score) : 0.0;

        // The top-two objective loses its gradient for a third concurrent straggler.
        // Detect a cluster near the peak in the measured assignment, once, so that
        // the objective stays fixed while the identity of the slowest island changes.
        const double peakBlend = std::ranges::max(initBlendP1);
        const bool multiPeak = hasScen && std::ranges::count_if(initBlendP1, [&](double t) {
            return t > ctx.targetRatio * initMeanBlendP1 &&
                   t - initMeanBlendP1 >= 0.75 * (peakBlend - initMeanBlendP1);
        }) > 2;
        // A spread of donors can miss the near-peak test. Broaden the P1
        // objective independently of multiPeak's traffic prices and caps.
        const auto countAboveMean106 = std::ranges::count_if(initBlendP1, [&](double t) {
            return t > 1.06 * initMeanBlendP1;
        });
        const bool multiDonor = multiPeak ||
            (enhanced && hasScen && countAboveMean106 >= 3 && peakBlend > 1.10 * initMeanBlendP1);
        WlVec initialMean{};
        for (const auto& row : ctx.islP1)
            for (std::size_t w = 0; w < nWl; ++w) initialMean[w] += row[w] / double(p);

        // Scale- and imbalance-adaptive trust-region caps unless explicitly overridden by user flags.
        const double excessImb = std::max(0.0, initRatio - ctx.targetRatio);
        // With several donors, limit cumulative cloning and reserve the same
        // fractional headroom for remote bits as for exports.
        double effMaxOpRepGrowth = std::max(0.0, ctx.maxOpRepGrowth);
        if (!ctx.maxOpRepGrowthExplicit) {
            if (multiPeak) effMaxOpRepGrowth = std::min(effMaxOpRepGrowth, 0.01);
            else effMaxOpRepGrowth += std::min(0.025, 0.06 * excessImb);
        }
        const double effMaxExportGrowth = ctx.maxExportGrowthExplicit
            ? std::max(0.0, ctx.maxExportGrowth)
            : (std::max(0.0, ctx.maxExportGrowth) + std::min(0.065, 0.16 * excessImb));
        const uint64_t maxAllowedActiveOps = static_cast<uint64_t>(
            std::llround(double(initActiveOps) * (1.0 + effMaxOpRepGrowth)));
        const int64_t maxAllowedExports = static_cast<int64_t>(
            std::llround(double(std::max<int64_t>(1, initExports)) * (1.0 + effMaxExportGrowth)));
        double remoteGrowth = std::max(0.0, ctx.maxRemoteBitsGrowth);
        if (multiPeak && !ctx.maxRemoteBitsGrowthExplicit)
            remoteGrowth = std::min(remoteGrowth, effMaxExportGrowth);
        const int64_t maxAllowedRemoteBits = std::max<int64_t>(
            initRemoteBits + (multiPeak ? 0 : 131072),
            static_cast<int64_t>(std::llround(double(initRemoteBits) * (1.0 + remoteGrowth))));
        const std::size_t baseMoveCap = std::max<std::size_t>(16u, (nVerts * 53u) / 1000u);
        const std::size_t maxAutoMoves = std::max<std::size_t>(baseMoveCap, nVerts / std::max<std::size_t>(p, 2));
        const std::size_t effMaxMoved = ctx.maxMovedVerticesExplicit
            ? ctx.maxMovedVertices
            : (baseMoveCap + static_cast<std::size_t>(std::llround(
                  std::clamp((initRatio - 1.15) / 0.30, 0.0, 1.0) *
                  double(maxAutoMoves - baseMoveCap))));

        auto evalObjWith = [&](uint32_t c1, const WlVec& v1, uint32_t c2, const WlVec& v2) -> double {
            double obj = 0.0;
            for (std::size_t w = 0; w < nWl; ++w) {
                double mx = 0.0, mx2 = 0.0, sq = 0.0, sm = 0.0;
                for (uint32_t c = 0; c < p; ++c) {
                    const double val = (c == c1) ? v1[w] : ((c == c2) ? v2[w] : curP1[c][w]);
                    if (val > mx) { mx2 = mx; mx = val; }
                    else if (val > mx2) { mx2 = val; }
                    sm += val;
                }
                // Anchor excess work to the measured mean. Raising the mean
                // with clones must not count as relieving an overloaded source.
                const double mn = multiDonor ? initialMean[w] : sm / double(p);
                for (uint32_t c = 0; c < p; ++c) {
                    const double val = (c == c1) ? v1[w] : ((c == c2) ? v2[w] : curP1[c][w]);
                    const double over = std::max(0.0, val - mn);
                    sq += over * over;
                }
                obj += ctx.wlWeights[w] * (multiDonor ? mx + std::sqrt(sq)
                    : mx + 0.15 * mx2 + 0.05 * std::sqrt(sq / double(p)));
            }
            return obj;
        };
        auto vBlendTick = [&](uint32_t v) -> double {
            double s = 0.0;
            for (std::size_t w = 0; w < nWl; ++w) s += ctx.wlWeights[w] * ctx.vertexTick[v][w];
            return s;
        };
        double cachedRatio = initRatio;
        auto needsBalance = [&]() -> bool {
            if (cachedRatio > ctx.targetRatio) return true;
            for (std::size_t w = 0; w < nWl; ++w) {
                double mx = 0.0, sm = 0.0;
                for (uint32_t c = 0; c < p; ++c) {
                    mx = std::max(mx, curP1[c][w]);
                    sm += curP1[c][w];
                }
                const double mn = sm / double(p);
                if (mn > 1e-6 && mx / mn > ctx.targetRatio + 0.02) return true;
            }
            return false;
        };

        auto updateWarm = [&](uint32_t root, uint32_t c, bool add, uint64_t& outOps, double& outLive) {
            if (trackExports && add) {
                for (uint32_t sid : ctx.rootOwnedStates[root]) {
                    if (sid >= ctx.numTrackedStates) continue;
                    const uint64_t oldRem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    const uint64_t newRem = readerMask[sid] & ~(uint64_t{1} << c);
                    changeTraffic(traffic, sid, stateOwner[sid], oldRem, c, newRem);
                    stateOwner[sid] = c;
                }
            }
            auto& refs = users_[c];
            work_ = roots_[root];
            while (!work_.empty()) {
                const auto op = work_.back();
                work_.pop_back();
                if (add ? refs[op]++ != 0 : --refs[op] != 0) continue;
                members_[op] ^= uint64_t{1} << c;
                const uint64_t sc = op < statCost.size() ? statCost[op] : 1u;
                const double lv = opLiveOf(op);
                ++outOps;
                outLive += lv;
                if (add) {
                    ++totalActiveOps;
                    load[c] += cost_[op];
                    statLoad[c] += sc;
                } else {
                    --totalActiveOps;
                    load[c] -= cost_[op];
                    statLoad[c] -= sc;
                }
                if (trackExports && ctx.opReadState[op] != none) {
                    const uint32_t sid = ctx.opReadState[op];
                    const uint64_t oldRem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    auto& rref = readerRefs[static_cast<std::size_t>(sid) * p + c];
                    if (add) {
                        if (rref++ == 0) readerMask[sid] |= (uint64_t{1} << c);
                    } else {
                        if (--rref == 0) readerMask[sid] &= ~(uint64_t{1} << c);
                    }
                    const uint64_t newRem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    changeTraffic(traffic, sid, stateOwner[sid], oldRem, stateOwner[sid], newRem);
                }
                work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
            }
        };

        const auto inc = incident(h);
        Indices pins(h.edges.size() * p, 0);
        for (std::size_t v = 0; v < nVerts; ++v)
            for (auto e : inc[v]) ++pins[e * p + part[v]];

        Indices seen(cost_.size(), 0);
        uint32_t stamp = 0;
        std::vector<uint32_t> sidOwnedStamp(ctx.numTrackedStates, 0);
        std::vector<uint32_t> sidReadStamp(ctx.numTrackedStates, 0);
        std::vector<uint32_t> sidSeenStamp(ctx.numTrackedStates, 0);
        uint32_t sidStamp = 0;
        std::vector<uint32_t> touchedSids;
        std::vector<Indices> deltaRawOps(p);
        std::vector<uint64_t> deltaOpsCnt(p);
        std::vector<uint64_t> deltaStat(p);
        std::vector<double> deltaLive(p);

        const std::size_t kColocMaxVerts = std::max<std::size_t>(16u, (nVerts * 27u) / 1000u);
        constexpr double clonePrice = 0.015;
        const WlVec zeroVec{};
        double baseObj = evalObjWith(none, zeroVec, none, zeroVec);

        // Price raw transfers as well as activity-weighted traffic. A wide,
        // rarely toggled state can still keep a large remote cone replicated.
        const double bitPrice = multiPeak && initRemoteBits > 0 ? p3RefTicks / double(initRemoteBits) : 0.0;
        const double exportPrice = p2RefTicks * double(p) / double(std::max<int64_t>(1, initExports));
        auto remoteCost = [&](uint32_t sid) {
            return ctx.stateP3Weight[sid] * p3TickPerUnit + double(ctx.stateBitWidth[sid]) * bitPrice;
        };
        auto curLive = initGuideLive;
        const double meanLive = std::accumulate(initGuideLive.begin(), initGuideLive.end(), 0.0) / double(p);
        auto livePenalty = [&](double live) {
            const double over = meanLive > 0.0 ? std::max(0.0, live / meanLive - 1.0) : 0.0;
            return 0.5 * initMeanBlendP1 * over * over;
        };

        // Count group rejections separately from failed destination trials.
        struct MoveStats {
            std::size_t size = 0, locked = 0, cold = 0, noDst = 0, noRelief = 0, noGain = 0;
            std::size_t localClone = 0, globalClone = 0, stat = 0, overshoot = 0, intake = 0, live = 0;
            std::size_t array = 0, exports = 0, bits = 0, splits = 0, families = 0, moved = 0;
        };
        std::vector<MoveStats> stats(p);
        double currentMean = initMeanBlendP1;
        auto overloaded = [&](uint32_t c) { return blendP1Of(c) > ctx.targetRatio * currentMean; };
        auto tryMoveGroup = [&](std::span<const uint32_t> group, double maxRepMult,
                                std::size_t& movedVerts, std::size_t& movedGroups,
                                bool colocMode = false, bool* trySiblings = nullptr) -> bool {
            if (group.empty()) return false;
            const uint32_t src = part[group.front()];
            auto& st = stats[src];
            if (movedVerts + group.size() > (colocMode ? kColocMaxVerts : effMaxMoved)) {
                ++st.size;
                return false;
            }
            WlVec grpTick{};
            double grpBlendTick = 0.0;
            for (uint32_t v : group) {
                if (part[v] != src || (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v])) {
                    ++st.locked;
                    return false;
                }
                for (std::size_t w = 0; w < nWl; ++w) {
                    grpTick[w] += ctx.vertexTick[v][w];
                    grpBlendTick += ctx.wlWeights[w] * ctx.vertexTick[v][w];
                }
            }
            if (!colocMode && grpBlendTick <= 1e-6) { ++st.noRelief; return false; }

            WlVec meanW{};
            const double meanBlend = currentMean;
            for (uint32_t c = 0; c < p; ++c)
                for (std::size_t w = 0; w < nWl; ++w) meanW[w] += curP1[c][w];
            for (std::size_t w = 0; w < nWl; ++w) meanW[w] /= double(p);
            const double srcBlend = blendP1Of(src);
            if (!colocMode) {
                bool srcOver = srcBlend > meanBlend * 1.02;
                if (!srcOver) {
                    for (std::size_t w = 0; w < nWl; ++w)
                        if (curP1[src][w] > meanW[w] * 1.04) { srcOver = true; break; }
                }
                const double sourceFloor = ctx.targetRatio + (enhanced ? 0.0 : 0.02);
                if (!srcOver || (multiPeak && srcBlend < meanBlend * sourceFloor)) {
                    ++st.cold;
                    return false;
                }
            }

            uint64_t candidates = 0;
            for (uint32_t dst = 0; dst < p; ++dst) {
                if (dst == src) continue;
                if (colocMode) {
                    if (blendP1Of(dst) < meanBlend * 1.01)
                        candidates |= (uint64_t{1} << dst);
                } else {
                    if (initBlendP1[dst] < meanBlend &&
                        blendP1Of(dst) < meanBlend * 0.995 &&
                        blendP1Of(dst) < srcBlend * 0.96)
                        candidates |= (uint64_t{1} << dst);
                }
            }
            if (!candidates) { ++st.noDst; return false; }

            Share share;
            for (uint32_t v : group) {
                share.live += attributed[v].live;
                share.ops += attributed[v].ops;
            }
            if (share.ops <= 0.0) { ++st.noRelief; return false; }
            auto fraction = [&](double live, uint64_t ops) {
                return std::min(1.0, share.live > 1e-9 ? live / share.live : double(ops) / share.ops);
            };
            const double avgLive = initGuideLive[src] / std::max<uint64_t>(1, initOps[src]);
            auto transferTicks = [&](double ticks, double frac, double live, uint64_t ops, double rate) {
                const double observed = ticks * frac;
                if (!hasScen || initGuideLive[src] <= 1e-6) return observed;
                const double guide = live * rate;
                const double upper = std::max(2.0 * guide, 4.0 * double(ops) * avgLive * rate);
                return std::clamp(observed, 0.5 * guide, upper);
            };

            const int64_t expBeforeRemove = traffic.exports;
            const int64_t rbitsBeforeRemove = traffic.remoteBits;
            const double p2BeforeRemove = traffic.p2;
            const double p3BeforeRemove = traffic.p3;
            const auto peakBefore = traffic.peak();
            uint64_t removedOps = 0;
            double removedLive = 0.0;
            for (uint32_t v : group)
                updateWarm(v, src, false, removedOps, removedLive);

            const double removedFrac = fraction(removedLive, removedOps);

            uint32_t best = src;
            double bestObj = baseObj;
            WlVec bestSrcP1{}, bestDstP1{}, bestSrcSum{}, bestDstSum{};

            if (colocMode || (removedOps > 0 && (removedFrac > 0.05 || removedOps >= 32))) {
                WlVec newSrcSum = curSum[src];
                WlVec newSrcP1 = curP1[src];
                for (std::size_t w = 0; w < nWl; ++w) {
                    const double dSum = transferTicks(grpTick[w], removedFrac, removedLive, removedOps,
                                                      ticksPerGuide[src][w]);
                    newSrcSum[w] = std::max(0.0, curSum[src][w] - dSum);
                    newSrcP1[w] = std::max(0.0, curP1[src][w] - dSum * alpha[src][w]);
                }

                const uint64_t totalStat = std::accumulate(statLoad.begin(), statLoad.end(), uint64_t{});
                const double avgStat = double(totalStat) / double(p);
                const uint64_t statCap = static_cast<uint64_t>(
                    std::max(avgStat * 1.85, double(totalStat) * 0.24));
                const double slack = std::max(0.0, srcBlend - meanBlend);
                const double relief = std::min(slack, grpBlendTick * removedFrac * invB);
                const bool hotGroup = !colocMode && group.size() > 1 &&
                    srcBlend > meanBlend * ctx.targetRatio && relief > 0.01 * meanBlend;
                const auto extra = static_cast<uint64_t>(std::min(0.01 * baseU / p, relief / clonePrice));
                const uint64_t localLimit = std::max(
                    static_cast<uint64_t>(std::ceil(double(removedOps) * maxRepMult)) + 8,
                    removedOps + (colocMode ? std::max<uint64_t>(256, extra) : extra));
                const uint64_t remaining =
                    maxAllowedActiveOps > totalActiveOps ? (maxAllowedActiveOps - totalActiveOps) : uint64_t{0};
                const uint64_t maxAddOps = hotGroup ? remaining : std::min(remaining, localLimit);

                if (!++stamp) { std::ranges::fill(seen, 0); ++stamp; }
                for (uint64_t bits = candidates; bits; bits &= bits - 1) {
                    const auto dst = static_cast<uint32_t>(std::countr_zero(bits));
                    deltaRawOps[dst].clear();
                    deltaOpsCnt[dst] = 0;
                    deltaStat[dst] = 0;
                    deltaLive[dst] = 0.0;
                }
                uint64_t activeCand = candidates;
                work_.clear();
                for (uint32_t v : group)
                    work_.insert(work_.end(), roots_[v].begin(), roots_[v].end());
                while (activeCand && !work_.empty()) {
                    const auto op = work_.back();
                    work_.pop_back();
                    auto missing = activeCand & ~members_[op];
                    if (!missing || seen[op] == stamp) continue;
                    seen[op] = stamp;
                    const uint64_t sc = op < statCost.size() ? statCost[op] : 1u;
                    const double lv = opLiveOf(op);
                    for (; missing; missing &= missing - 1) {
                        const auto dst = static_cast<uint32_t>(std::countr_zero(missing));
                        ++deltaOpsCnt[dst];
                        deltaStat[dst] += sc;
                        deltaLive[dst] += lv;
                        if (deltaOpsCnt[dst] > maxAddOps || statLoad[dst] + deltaStat[dst] > statCap) {
                            if (deltaOpsCnt[dst] > maxAddOps) {
                                if (maxAddOps == remaining) ++st.globalClone;
                                else ++st.localClone;
                                if (trySiblings) *trySiblings = true;
                            } else ++st.stat;
                            activeCand &= ~(uint64_t{1} << dst);
                            continue;
                        }
                        if (trackExports && ctx.opReadState[op] != none)
                            deltaRawOps[dst].push_back(op);
                    }
                    work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
                }

                for (uint64_t bits = activeCand; bits; bits &= bits - 1) {
                    const auto dst = static_cast<uint32_t>(std::countr_zero(bits));
                    const int64_t netNewClones = static_cast<int64_t>(deltaOpsCnt[dst]) - static_cast<int64_t>(removedOps);
                    const double addedFrac = fraction(deltaLive[dst], deltaOpsCnt[dst]);
                    WlVec newDstSum = curSum[dst];
                    WlVec newDstP1 = curP1[dst];
                    double newDstBlend = 0.0, newSrcBlend = 0.0;
                    bool overshoot = false;
                    for (std::size_t w = 0; w < nWl; ++w) {
                        const double dSum = transferTicks(grpTick[w], addedFrac, deltaLive[dst], deltaOpsCnt[dst],
                                                          ticksPerGuide[src][w]);
                        // Charge incoming work at its source rate. A lightly loaded
                        // destination's P1 includes fixed stalls that do not migrate.
                        const double rate = std::max(alpha[src][w], invB);
                        const double effAlphaDst = multiDonor ? rate : 0.5 * (alphaDst[dst][w] + rate);
                        newDstSum[w] = curSum[dst][w] + dSum;
                        newDstP1[w] = curP1[dst][w] + dSum * effAlphaDst;
                        newDstBlend += ctx.wlWeights[w] * newDstP1[w];
                        newSrcBlend += ctx.wlWeights[w] * newSrcP1[w];
                        if (newDstP1[w] > std::max(meanW[w] * 1.05, curP1[src][w] - 1.0))
                            overshoot = true;
                    }
                    const double blendLimit = colocMode ? (meanBlend * 1.025)
                                                        : (meanBlend * 1.03);
                    if (overshoot || newDstBlend > blendLimit) { ++st.overshoot; continue; }
                    if (multiPeak && curLive[dst] + deltaLive[dst] > 1.2 * meanLive) { ++st.live; continue; }
                    // Large indivisible transfers may fill a cool island to the mean;
                    // keep normal intake damping for incremental moves.
                    if (!colocMode) {
                        const double gap = std::max(0.0, meanBlend - initBlendP1[dst]);
                        const double maxDstIntake = initBlendP1[dst] +
                            std::max(0.04 * meanBlend, hotGroup ? gap : 0.85 * gap);
                        if (newDstBlend > maxDstIntake) { ++st.intake; continue; }
                    }

                    trial = traffic;
                    bool violatesHeavyArrayGuard = false;
                    if (trackExports) {
                        if (!++sidStamp) {
                            std::ranges::fill(sidOwnedStamp, 0);
                            std::ranges::fill(sidReadStamp, 0);
                            std::ranges::fill(sidSeenStamp, 0);
                            ++sidStamp;
                        }
                        touchedSids.clear();
                        for (uint32_t v : group) {
                            for (uint32_t sid : ctx.rootOwnedStates[v]) {
                                if (sid >= ctx.numTrackedStates) continue;
                                sidOwnedStamp[sid] = sidStamp;
                                if (sidSeenStamp[sid] != sidStamp) {
                                    sidSeenStamp[sid] = sidStamp;
                                    touchedSids.push_back(sid);
                                }
                            }
                        }
                        for (uint32_t op : deltaRawOps[dst]) {
                            const uint32_t sid = ctx.opReadState[op];
                            if (sid >= ctx.numTrackedStates) continue;
                            sidReadStamp[sid] = sidStamp;
                            if (sidSeenStamp[sid] != sidStamp) {
                                sidSeenStamp[sid] = sidStamp;
                                touchedSids.push_back(sid);
                            }
                        }
                        for (uint32_t sid : touchedSids) {
                            const uint64_t oldMask = readerMask[sid];
                            const uint32_t oldOwn = stateOwner[sid];
                            const uint64_t oldRem = oldMask & ~(uint64_t{1} << oldOwn);
                            const uint64_t newMask = oldMask | (sidReadStamp[sid] == sidStamp ? (uint64_t{1} << dst) : 0ull);
                            const uint32_t newOwn = (sidOwnedStamp[sid] == sidStamp) ? dst : oldOwn;
                            const uint64_t newRem = newMask & ~(uint64_t{1} << newOwn);
                            if (hasNoNewExp && ctx.stateNoNewExport[sid] && oldRem == 0ull && newRem != 0ull) {
                                violatesHeavyArrayGuard = true;
                                break;
                            }
                            changeTraffic(trial, sid, oldOwn, oldRem, newOwn, newRem);
                        }
                    }
                    if (violatesHeavyArrayGuard) { ++st.array; continue; }
                    if (trial.exports > maxAllowedExports) { ++st.exports; continue; }
                    if (trial.remoteBits > maxAllowedRemoteBits) { ++st.bits; continue; }

                    const double clonePen = clonePrice *
                        double(multiDonor ? netNewClones : std::max<int64_t>(0, netNewClones));
                    const auto peak = trial.peak();
                    const double p23DeltaTicks = hasP23Weights
                        ? phaseDelta(trial.p2 - p2BeforeRemove, p2TickPerUnit, peak.p2 - peakBefore.p2, initPeak.p2,
                                     peak.exportBytes - peakBefore.exportBytes, initPeak.exportBytes, p2RefTicks) +
                          phaseDelta(trial.p3 - p3BeforeRemove, p3TickPerUnit, peak.p3 - peakBefore.p3, initPeak.p3,
                                     peak.readBytes - peakBefore.readBytes, initPeak.readBytes, p3RefTicks)
                        : (double(std::max<int64_t>(0, trial.exports - expBeforeRemove)) * 0.25 +
                           double(std::max<int64_t>(0, trial.remoteBits - rbitsBeforeRemove)) * 0.0003);
                    if (colocMode && p23DeltaTicks >= -1e-3) { ++st.noGain; continue; }
                    double penalty = 0.0;
                    if (multiPeak) {
                        penalty += double(trial.exports - expBeforeRemove) * exportPrice +
                                   double(trial.remoteBits - rbitsBeforeRemove) * bitPrice;
                        // Prefer whole modules.
                        if (!colocMode)
                            penalty += (group.size() == 1 ? 0.0001 : 0.00005) * initMeanBlendP1;
                        penalty += livePenalty(curLive[dst] + deltaLive[dst]) - livePenalty(curLive[dst]) +
                                   livePenalty(curLive[src] - removedLive) - livePenalty(curLive[src]);
                    }
                    // Credit spare capacity only up to actual source relief.
                    if (multiDonor && meanBlend > 0.0) {
                        const double spare = std::max(0.0, meanBlend - blendP1Of(dst));
                        const double shifted = std::min(srcBlend - newSrcBlend, newDstBlend - blendP1Of(dst));
                        penalty -= spare / meanBlend * shifted;
                    }
                    const double candObj = penalty + evalObjWith(src, newSrcP1, dst, newDstP1) + clonePen + p23DeltaTicks;
                    if (candObj + 1e-4 >= baseObj) ++st.noGain;
                    if (candObj + 1e-4 < bestObj) {
                        bestObj = candObj;
                        best = dst;
                        bestSrcP1 = newSrcP1;
                        bestDstP1 = newDstP1;
                        bestSrcSum = newSrcSum;
                        bestDstSum = newDstSum;
                    }
                }
            } else {
                ++st.noRelief;
                if (trySiblings) *trySiblings = true;
            }

            if (best != src) {
                uint64_t dummyOps = 0;
                double dummyLive = 0.0;
                for (uint32_t v : group) {
                    for (auto e : inc[v]) {
                        --pins[e * p + src];
                        ++pins[e * p + best];
                    }
                    part[v] = best;
                    updateWarm(v, best, true, dummyOps, dummyLive);
                }
                curLive[src] -= removedLive;
                curLive[best] += dummyLive;
                curP1[src] = bestSrcP1;
                curP1[best] = bestDstP1;
                curSum[src] = bestSrcSum;
                curSum[best] = bestDstSum;
                currentMean = 0.0;
                for (uint32_t c = 0; c < p; ++c) currentMean += blendP1Of(c);
                currentMean /= double(p);
                cachedRatio = ratioOf(curP1);
                st.moved += group.size();
                baseObj = evalObjWith(none, zeroVec, none, zeroVec);
                movedVerts += group.size();
                ++movedGroups;
                return true;
            }
            uint64_t dummyOps = 0;
            double dummyLive = 0.0;
            for (uint32_t v : group)
                updateWarm(v, src, true, dummyOps, dummyLive);
            return false;
        };

        Indices order(nVerts);
        std::iota(order.begin(), order.end(), 0u);
        std::ranges::stable_sort(order, std::greater{}, [&](uint32_t v) { return vBlendTick(v); });

        std::size_t totalMovedVerts = 0, totalMovedGroups = 0;
        const std::array<double, 6> repSchedule{1.10, 1.20, 1.35, 1.50, 1.65, 1.80};

        auto prefixAtDepth = [multiPeak](const std::string& sym, unsigned depth) -> std::string_view {
            std::string_view sv(sym);
            if (sv.starts_with("@OP:")) {
                if (!multiPeak) return {};
                sv.remove_prefix(4);
            } else if (sv.starts_with("@VAL:")) sv.remove_prefix(5);
            const bool hasDollar = sv.find('$') != std::string_view::npos;
            std::size_t pos = 0;
            for (unsigned d = 0; d < depth; ++d) {
                const auto next = hasDollar ? sv.find('$', pos) : sv.find_first_of("._/", pos);
                if (next == std::string_view::npos) return sv;
                pos = next + 1;
            }
            return sv.substr(0, pos > 0 ? pos - 1 : 0);
        };

        // Phase B1: RTL Hierarchy Submodule-Cone Moves + Shared-Hyperedge Closure.
        const std::size_t maxModVerts =
            std::max<std::size_t>(16u, std::max((nVerts * 30u) / 1000u, nVerts / (2 * p)));
        std::size_t closureTrials = 0, closureMoves = 0;
        Indices edgeHits(h.edges.size());
        std::vector<uint8_t> inCluster(nVerts);
        auto tryClosure = [&](const Indices& seed, double mult) {
            const uint32_t src = part[seed.front()];
            const auto limit = std::min(maxModVerts, effMaxMoved - totalMovedVerts);
            if (seed.size() >= limit) return false;
            Indices edges, cluster = seed;
            for (uint32_t v : seed) {
                inCluster[v] = 1;
                for (auto e : inc[v])
                    if (++edgeHits[e] == 1) edges.push_back(e);
            }
            std::vector<std::pair<double, uint32_t>> ranked;
            for (auto e : edges) {
                const auto missing = pins[e * p + src] - edgeHits[e];
                edgeHits[e] = 0;
                if (!missing || seed.size() + missing > limit) continue;
                ranked.emplace_back(double(h.edges[e].weight) / missing, e);
            }
            std::ranges::sort(ranked, std::greater{});
            bool moved = false;
            std::size_t next = 0;
            const auto largeGrowth = std::max<std::size_t>(128, seed.size());
            for (auto growth : {std::max<std::size_t>(8, seed.size() / 4), largeGrowth}) {
                const auto cap = std::min(limit, seed.size() + growth);
                const auto prior = cluster.size();
                while (next < ranked.size() && cluster.size() < cap) {
                    const auto& nodes = h.edges[ranked[next].second].nodes;
                    std::size_t extra = 0;
                    bool locked = false;
                    for (auto v : nodes) {
                        if (part[v] != src || inCluster[v]) continue;
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) { locked = true; break; }
                        ++extra;
                    }
                    if (!locked && cluster.size() + extra > cap && growth < largeGrowth) break;
                    ++next;
                    if (locked || cluster.size() + extra > cap) continue;
                    for (auto v : nodes) {
                        if (part[v] != src || inCluster[v]) continue;
                        cluster.push_back(v);
                        inCluster[v] = 1;
                    }
                }
                if (cluster.size() == prior) continue;
                ++closureTrials;
                if (tryMoveGroup(cluster, mult, totalMovedVerts, totalMovedGroups)) {
                    ++closureMoves;
                    moved = true;
                    break;
                }
            }
            for (auto v : cluster) inCluster[v] = 0;
            return moved;
        };

        // A shallow prefix alone lumps unrelated counters together. Strip
        // trailing indices (including both bounds of a histogram bucket).
        auto indexedStem = [](std::string_view sym) -> std::string_view {
            const auto sep = sym.find('$');
            if (sep == sym.npos || sep == 0 || sym.find('$', sep + 1) != sym.npos || sym.starts_with('@'))
                return {};
            const auto end = sym.size();
            while (sym.size() > sep + 1) {
                const auto digits = sym.find_last_not_of("0123456789") + 1;
                if (digits == sym.size()) break;
                sym = sym.substr(0, digits);
                if (sym.ends_with('_')) sym.remove_suffix(1);
            }
            return sym.size() > sep + 1 && sym.size() < end ? sym : std::string_view{};
        };
        // Keep roots sharing a strong, local fanin adjacent across batch boundaries.
        auto familyOrder = [&](uint32_t v) {
            uint32_t best = none;
            for (auto e : inc[v]) {
                if (pins[e * p + part[v]] < 2 || h.edges[e].nodes.size() > 32) continue;
                if (best == none || h.edges[e].weight > h.edges[best].weight) best = e;
            }
            return std::pair{best, std::string_view(ctx.vertexSymbol[v])};
        };

        std::vector<double> modRepSchedule{1.35, 2.00, 3.00};
        if (excessImb > 0.06) modRepSchedule.push_back(4.50);
        if (needsBalance() && ctx.vertexSymbol.size() == nVerts) {
            for (const double modRepMult : modRepSchedule) {
                std::size_t closureBudget = 256;
                const bool firstPass = modRepMult == modRepSchedule.front();
                for (const unsigned depth : {0u, 8u, 1u, 7u, 6u, 5u, 9u, 10u, 11u}) {
                    const bool family = depth == 0u;
                    if (family && (!enhanced || !firstPass)) continue;
                    if (depth == 1u && !multiPeak) continue;
                    if (!needsBalance() || totalMovedVerts >= effMaxMoved) break;
                    std::unordered_map<std::string, Indices> modGroups;
                    for (uint32_t v = 0; v < nVerts; ++v) {
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) continue;
                        if (ctx.vertexSymbol[v].empty()) continue;
                        if (family && !overloaded(part[v])) continue;
                        const auto pfx = family ? indexedStem(ctx.vertexSymbol[v])
                                                : prefixAtDepth(ctx.vertexSymbol[v], depth);
                        if (pfx.empty()) continue;
                        modGroups[std::to_string(part[v]) + "|" + std::string(pfx)].push_back(v);
                    }
                    std::vector<std::pair<double, Indices>> rankedMods;
                    rankedMods.reserve(modGroups.size());
                    for (auto& [k, verts] : modGroups) {
                        if (verts.size() < (family ? 4u : 2u)) continue;
                        if (verts.size() > maxModVerts && (!enhanced || !firstPass || !overloaded(part[verts.front()])))
                            continue;
                        double ts = 0.0;
                        for (uint32_t v : verts) ts += vBlendTick(v);
                        if (ts > 1e-3) rankedMods.emplace_back(ts, std::move(verts));
                    }
                    std::ranges::stable_sort(rankedMods, std::greater{}, [](const auto& kv) { return kv.first; });
                    for (auto& ranked : rankedMods) {
                        auto& verts = ranked.second;
                        if (!needsBalance() || totalMovedVerts >= effMaxMoved) break;
                        const auto src = part[verts.front()];
                        if (!family) {
                            bool trySiblings = false;
                            if (verts.size() > maxModVerts) {
                                ++stats[src].size;
                            } else if (tryMoveGroup(verts, modRepMult, totalMovedVerts, totalMovedGroups,
                                                    false, &trySiblings)) {
                                continue;
                            }
                            if (closureBudget && trySiblings) {
                                --closureBudget;
                                if (tryClosure(verts, modRepMult)) continue;
                            }
                        }
                        // Try recursive subdivision on the first pass, then leave
                        // the higher replication budgets for whole modules.
                        const bool baseSplit = multiPeak && firstPass && (depth == 8u || depth == 1u);
                        if (enhanced) {
                            if (!firstPass || !overloaded(src) || (!family && verts.size() < 8)) continue;
                        } else if (verts.size() < 16 || (!baseSplit && depth != 11u)) continue;
                        if (family) std::ranges::sort(verts, {}, familyOrder);
                        else std::ranges::stable_sort(verts, {}, [&](uint32_t v) -> const auto& {
                            return ctx.vertexSymbol[v];
                        });
                        const auto limit = family ? std::min<std::size_t>(32, maxModVerts) : maxModVerts;
                        auto split = [&](auto&& self, std::span<const uint32_t> batch) -> void {
                            if (totalMovedVerts >= effMaxMoved || !needsBalance()) return;
                            if (enhanced && !overloaded(part[batch.front()])) return;
                            if (batch.size() <= limit && (family || batch.size() < verts.size())) {
                                if (family) ++stats[src].families;
                                if (tryMoveGroup(batch, modRepMult, totalMovedVerts, totalMovedGroups)) return;
                                if (!enhanced && !baseSplit) return;
                            }
                            if (batch.size() < 8) return;
                            ++stats[src].splits;
                            const auto mid = batch.size() / 2;
                            self(self, batch.first(mid));
                            self(self, batch.subspan(mid));
                        };
                        split(split, verts);
                    }
                }
            }
        }

        // Phase A/B: Single-vertex and sibling-cone boundary moves.
        for (unsigned pass = 0; pass < repSchedule.size(); ++pass) {
            if (!needsBalance() || totalMovedVerts >= effMaxMoved) break;
            std::size_t passMoved = 0;
            for (uint32_t v : order) {
                if (!needsBalance() || totalMovedVerts >= effMaxMoved) break;
                const uint32_t one[1] = {v};
                if (tryMoveGroup(one, repSchedule[pass], totalMovedVerts, totalMovedGroups))
                    ++passMoved;
            }
            if (needsBalance() && totalMovedVerts < effMaxMoved && pass >= 1) {
                std::vector<std::pair<double, uint32_t>> candEdges;
                for (uint32_t e = 0; e < h.edges.size(); ++e) {
                    const auto& en = h.edges[e].nodes;
                    if (en.size() < 2 || en.size() > 32) continue;
                    const uint32_t c0 = part[en.front()];
                    if (pins[e * p + c0] != en.size()) continue;
                    double tickSum = 0.0;
                    bool hasPinned = false;
                    for (uint32_t v : en) {
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) { hasPinned = true; break; }
                        tickSum += vBlendTick(v);
                    }
                    if (!hasPinned && tickSum > 1e-3)
                        candEdges.emplace_back(tickSum, e);
                }
                std::ranges::stable_sort(candEdges, std::greater{}, [](const auto& kv) { return kv.first; });
                std::size_t triedClus = 0;
                for (const auto& [ts, e] : candEdges) {
                    (void)ts;
                    if (!needsBalance() || totalMovedVerts >= effMaxMoved || triedClus >= 256)
                        break;
                    ++triedClus;
                    if (tryMoveGroup(h.edges[e].nodes, repSchedule[pass], totalMovedVerts, totalMovedGroups))
                        ++passMoved;
                }
            }
            if (passMoved == 0 && pass >= 2) break;
        }

        // Phase C: Hot-Export Pull-Back / Shadow-Traffic Co-Location Pass (dedicated budget).
        std::size_t colocMovedVerts = 0, colocMovedGroups = 0;
        if (ctx.allowExportColoc && hasP23Weights) {
            std::vector<double> consumerHotScore(nVerts, 0.0);
            if (!ctx.topoOps.empty()) {
                struct HotRemote {
                    double score;
                    uint32_t sid;
                    uint32_t remIsl;
                };
                std::vector<HotRemote> hotPairs;
                for (uint32_t sid = 0; sid < ctx.numTrackedStates; ++sid) {
                    const uint64_t rem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    if (rem == 0ull) continue;
                    const double perRemScore = remoteCost(sid);
                    if (perRemScore < 0.5) continue;
                    for (uint64_t bits = rem; bits; bits &= bits - 1) {
                        const auto c = static_cast<uint32_t>(std::countr_zero(bits));
                        hotPairs.push_back({perRemScore, sid, c});
                    }
                }
                std::ranges::stable_sort(hotPairs, std::greater{}, &HotRemote::score);
                if (hotPairs.size() > 64) hotPairs.resize(64);
                if (!hotPairs.empty()) {
                    std::vector<uint64_t> sidToHotMask(ctx.numTrackedStates, 0ull);
                    for (std::size_t b = 0; b < hotPairs.size(); ++b)
                        sidToHotMask[hotPairs[b].sid] |= (uint64_t{1} << b);
                    std::vector<uint64_t> opHotMask(members_.size(), 0ull);
                    for (uint32_t op : ctx.topoOps) {
                        if (op >= members_.size()) continue;
                        uint64_t m = 0ull;
                        const uint32_t sid = ctx.opReadState[op];
                        if (sid != none && sidToHotMask[sid] != 0ull) {
                            for (uint64_t bits = sidToHotMask[sid]; bits; bits &= bits - 1) {
                                const auto b = static_cast<std::size_t>(std::countr_zero(bits));
                                if (members_[op] & (uint64_t{1} << hotPairs[b].remIsl))
                                    m |= (uint64_t{1} << b);
                            }
                        }
                        for (uint32_t d : inputs_[op]) m |= opHotMask[d];
                        opHotMask[op] = m;
                    }
                    std::vector<Indices> consumers(hotPairs.size());
                    for (uint32_t v = 0; v < nVerts; ++v) {
                        uint64_t vm = 0ull;
                        for (uint32_t r : roots_[v])
                            if (r < opHotMask.size()) vm |= opHotMask[r];
                        if (!vm) continue;
                        const uint32_t pv = part[v];
                        for (uint64_t bits = vm; bits; bits &= bits - 1) {
                            const auto b = static_cast<std::size_t>(std::countr_zero(bits));
                            if (hotPairs[b].remIsl == pv) consumers[b].push_back(v);
                        }
                    }
                    for (std::size_t b = 0; b < consumers.size(); ++b) {
                        const auto& readers = consumers[b];
                        if (readers.empty()) continue;
                        for (auto v : readers) {
                            if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) continue;
                            consumerHotScore[v] += hotPairs[b].score / double(readers.size());
                        }
                        if (readers.size() > 1 && readers.size() <= maxModVerts)
                            tryMoveGroup(readers, 1.80, colocMovedVerts, colocMovedGroups, true);
                    }
                }
            }
            auto hotScoreOf = [&](uint32_t v) -> double {
                if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) return 0.0;
                double hs = consumerHotScore[v];
                for (uint32_t sid : ctx.rootOwnedStates[v]) {
                    if (sid >= ctx.numTrackedStates) continue;
                    const uint64_t rem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    if (rem == 0ull) continue;
                    hs += ctx.stateP2Weight[sid] * p2TickPerUnit +
                          (multiPeak ? double(std::popcount(rem)) * remoteCost(sid)
                                     : double(std::popcount(rem)) * ctx.stateP3Weight[sid] * p3TickPerUnit);
                }
                return hs;
            };
            // Phase C1a: Fine-grained RTL sub-module pull-back (depths 9, 8; 2..64 verts).
            if (ctx.vertexSymbol.size() == nVerts && colocMovedVerts < kColocMaxVerts) {
                for (const unsigned depth : {9u, 8u}) {
                    if (colocMovedVerts >= kColocMaxVerts) break;
                    std::unordered_map<std::string, Indices> modGroups;
                    for (uint32_t v = 0; v < nVerts; ++v) {
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) continue;
                        if (ctx.vertexSymbol[v].empty()) continue;
                        const auto pfx = prefixAtDepth(ctx.vertexSymbol[v], depth);
                        if (pfx.empty()) continue;
                        modGroups[std::to_string(part[v]) + "|" + std::string(pfx)].push_back(v);
                    }
                    std::vector<std::pair<double, Indices>> rankedMods;
                    rankedMods.reserve(modGroups.size());
                    for (auto& [k, verts] : modGroups) {
                        if (verts.size() < 2 || verts.size() > 64) continue;
                        double hs = 0.0;
                        for (uint32_t v : verts) hs += hotScoreOf(v);
                        if (hs >= 2.0) rankedMods.emplace_back(hs, std::move(verts));
                    }
                    std::ranges::stable_sort(rankedMods, std::greater{}, [](const auto& kv) { return kv.first; });
                    std::size_t triedMods = 0;
                    for (const auto& [hs, verts] : rankedMods) {
                        (void)hs;
                        if (colocMovedVerts >= kColocMaxVerts || triedMods >= 400) break;
                        ++triedMods;
                        tryMoveGroup(verts, 1.80, colocMovedVerts, colocMovedGroups, /*colocMode=*/true);
                    }
                }
            }
            // Phase C1b: Sibling-cone private hyperedge pull-back (2..32 pins).
            if (colocMovedVerts < kColocMaxVerts) {
                std::vector<std::pair<double, uint32_t>> candEdges;
                for (uint32_t e = 0; e < h.edges.size(); ++e) {
                    const auto& en = h.edges[e].nodes;
                    if (en.size() < 2 || en.size() > 32) continue;
                    const uint32_t c0 = part[en.front()];
                    if (pins[e * p + c0] != en.size()) continue;
                    double hs = 0.0;
                    bool hasPinned = false;
                    for (uint32_t v : en) {
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) { hasPinned = true; break; }
                        hs += hotScoreOf(v);
                    }
                    if (!hasPinned && hs >= 1.5) candEdges.emplace_back(hs, e);
                }
                std::ranges::stable_sort(candEdges, std::greater{}, [](const auto& kv) { return kv.first; });
                std::size_t triedEdges = 0;
                for (const auto& [hs, e] : candEdges) {
                    (void)hs;
                    if (colocMovedVerts >= kColocMaxVerts || triedEdges >= 400) break;
                    ++triedEdges;
                    tryMoveGroup(h.edges[e].nodes, 1.80, colocMovedVerts, colocMovedGroups, /*colocMode=*/true);
                }
            }
            // Phase C2: Single-vertex hot-export pull-back.
            if (colocMovedVerts < kColocMaxVerts) {
                std::vector<std::pair<double, uint32_t>> hotExpVerts;
                for (uint32_t v = 0; v < nVerts; ++v) {
                    const double hs = hotScoreOf(v);
                    if (hs > 0.0) hotExpVerts.emplace_back(hs, v);
                }
                std::ranges::stable_sort(hotExpVerts, std::greater{}, [](const auto& kv) { return kv.first; });
                std::size_t triedColoc = 0;
                for (const auto& [hs, v] : hotExpVerts) {
                    (void)hs;
                    if (colocMovedVerts >= kColocMaxVerts || triedColoc >= 2500) break;
                    ++triedColoc;
                    const uint32_t one[1] = {v};
                    tryMoveGroup(one, 1.65, colocMovedVerts, colocMovedGroups, /*colocMode=*/true);
                }
            }
            totalMovedVerts += colocMovedVerts;
            totalMovedGroups += colocMovedGroups;
        }

        const double finRatio = ratioOf(curP1);
        if (core::generationFlag("mtask-debug") && (enhanced || peakBlend <= ctx.targetRatio * initMeanBlendP1)) {
            std::fprintf(stderr, "[mtask-dbg-warmstart] multiPeak=%d multiDonor=%d above106=%zu mean=%.0f search=%s\n",
                         multiPeak, multiDonor, std::size_t(countAboveMean106), initMeanBlendP1,
                         enhanced ? "refined" : "base");
            for (uint32_t c = 0; c < p; ++c) {
                const auto& st = stats[c];
                std::fprintf(stderr, "[mtask-dbg-warmstart] I%u P1=%.0f->%.0f moved=%zu splits=%zu families=%zu "
                             "reject(size=%zu locked=%zu cold=%zu noDst=%zu noRelief=%zu) "
                             "dst(localClone=%zu globalClone=%zu stat=%zu overshoot=%zu intake=%zu live=%zu "
                             "array=%zu exports=%zu bits=%zu noGain=%zu)\n",
                             c, initBlendP1[c], blendP1Of(c), st.moved, st.splits, st.families,
                             st.size, st.locked, st.cold, st.noDst, st.noRelief, st.localClone, st.globalClone,
                             st.stat, st.overshoot, st.intake, st.live, st.array, st.exports, st.bits, st.noGain);
            }
            for (std::size_t w = 0; w < nWl; ++w) {
                std::fprintf(stderr, "[mtask-dbg-warmstart-p1] workload=%zu predicted=[", w);
                for (uint32_t c = 0; c < p; ++c)
                    std::fprintf(stderr, "%s%.0f", c ? "," : "", curP1[c][w]);
                std::fprintf(stderr, "]\n");
            }
        }
        WarmResult result{finRatio, totalActiveOps, traffic.exports, traffic.remoteBits};
        std::snprintf(result.summary.data(), result.summary.size(),
                     "[mtask-dbg-warmstart] moved=%zu(%zu grp, coloc=%zu/%zu grp) cap(mv=%zu expG=%.3f repG=%.3f mod=%zu) "
                     "opRep=%.3fx->%.3fx exports=%lld->%lld remoteBits=%lld->%lld predMaxMean=%.3fx->%.3fx closure=%zu/%zu\n",
                     totalMovedVerts, totalMovedGroups, colocMovedVerts, colocMovedGroups,
                     effMaxMoved, effMaxExportGrowth, effMaxOpRepGrowth, maxModVerts,
                     double(initActiveOps) / baseU, double(totalActiveOps) / baseU,
                     static_cast<long long>(initExports), static_cast<long long>(traffic.exports),
                     static_cast<long long>(initRemoteBits), static_cast<long long>(traffic.remoteBits),
                     initRatio, finRatio, closureMoves, closureTrials);
        return result;
    }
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

std::optional<HierGeometry> resolveHierGeometry(std::size_t simThreads, std::size_t physicalCcds) {
    if (!core::generationFlag("hier-repcut")) return std::nullopt;
    if (simThreads <= 1 || simThreads > 256) return std::nullopt;
    const std::size_t P = std::max<std::size_t>(1, physicalCcds);
    if (simThreads % P != 0) return std::nullopt;
    const std::size_t L = simThreads / P;

    std::size_t I = P;
    if (const char* v = core::generationOption("hier-islands"); v && v[0] != '\0') {
        char* end = nullptr;
        const unsigned long long parsed = std::strtoull(v, &end, 10);
        if (end != v && *end == '\0' && parsed > 0) I = static_cast<std::size_t>(parsed);
    }
    if (I <= 1 || I > 64 || (simThreads % I) != 0) return std::nullopt;
    const std::size_t B = simThreads / I;
    if (B == 0 || (L % B) != 0) return std::nullopt;

    HierGeometry g;
    g.logicalIslands = static_cast<uint32_t>(I);
    g.lanesPerIsland = static_cast<uint32_t>(B);
    g.physicalCcds = static_cast<uint32_t>(P);
    g.lanesPerPhysicalCcd = static_cast<uint32_t>(L);
    g.physicalCcdOfIsland.resize(I);
    for (std::size_t i = 0; i < I; ++i)
        g.physicalCcdOfIsland[i] = static_cast<uint32_t>((i * B) / L);
    g.globalLaneOf.resize(simThreads);
    std::iota(g.globalLaneOf.begin(), g.globalLaneOf.end(), 0u);
    return g;
}

// Exact O(I * 2^I) maximum-weight perfect matching for pairing I=2P logical islands onto P physical CCDs
// (maximizes L3-local intra-CCD state traffic; for I=16 uses 65,536 memo entries, <0.5ms).
static Indices solvePhysicalPairing(std::span<const uint64_t> traffic, uint32_t I) {
    Indices lane(I);
    std::iota(lane.begin(), lane.end(), 0u);
    if (I < 2 || (I & 1u) != 0u || I > 16) return lane;
    const uint32_t fullMask = (1u << I) - 1u;
    std::vector<int64_t> memo(size_t{1} << I, -1);
    std::vector<uint8_t> choice(size_t{1} << I, 0u);
    memo[0] = 0;
    auto dp = [&](auto&& self, uint32_t mask) -> int64_t {
        if (memo[mask] >= 0) return memo[mask];
        const uint32_t i = static_cast<uint32_t>(std::countr_zero(mask));
        const uint32_t rest = mask & ~(1u << i);
        int64_t best = -1;
        uint8_t bestJ = 0;
        for (uint32_t m = rest; m; m &= m - 1) {
            const uint32_t j = static_cast<uint32_t>(std::countr_zero(m));
            // traffic is symmetric (traffic[i*I+j] == traffic[j*I+i]); charge once per pair.
            const int64_t w = static_cast<int64_t>(std::min<uint64_t>(traffic[i * I + j], uint64_t{1} << 50));
            const int64_t val = w + self(self, rest & ~(1u << j));
            if (val > best) {
                best = val;
                bestJ = static_cast<uint8_t>(j);
            }
        }
        choice[mask] = bestJ;
        return memo[mask] = best;
    };
    dp(dp, fullMask);
    uint32_t mask = fullMask;
    uint32_t nextCanon = 0;
    while (mask) {
        const uint32_t i = static_cast<uint32_t>(std::countr_zero(mask));
        const uint32_t j = choice[mask];
        lane[i] = nextCanon++;
        lane[j] = nextCanon++;
        mask &= ~(1u << i);
        mask &= ~(1u << j);
    }
    return lane;
}

static std::vector<int32_t> quantizeCutWeights(std::span<const uint64_t> raw, uint64_t maxSum) {
    uint64_t sum = 0;
    for (auto w : raw) sum += std::max<uint64_t>(1, w);
    std::vector<int32_t> out(raw.size(), 1);
    if (sum == 0) return out;
    const double sc = sum > maxSum ? static_cast<double>(maxSum) / static_cast<double>(sum) : 1.0;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const double v = std::max(1.0, static_cast<double>(std::max<uint64_t>(1, raw[i])) * sc);
        out[i] = static_cast<int32_t>(std::min<double>(v, static_cast<double>(INT32_MAX / 4)));
    }
    return out;
}

// Outer C-way KM1 hypergraph cut via built-in zero-dependency native-km1.hpp.
static Indices solveKm1Outer(const HyperGraph& h, std::span<const uint64_t> rawVW,
                             std::span<const uint64_t> rawEW, uint32_t C, double imbalance) {
    const std::size_t nv = rawVW.size();
    if (C <= 1 || nv < C) {
        Indices part(nv, 0);
        for (std::size_t i = 0; i < nv; ++i) part[i] = static_cast<uint32_t>(i % std::max<uint32_t>(1, C));
        return part;
    }
    const auto vw = quantizeCutWeights(rawVW, uint64_t{1} << 29);
    std::vector<std::size_t> offs;
    offs.reserve(h.edges.size() + 1);
    offs.push_back(0);
    std::vector<uint32_t> pins;
    std::vector<uint64_t> filteredEW;
    filteredEW.reserve(h.edges.size());
    for (std::size_t e = 0; e < h.edges.size(); ++e) {
        if (h.edges[e].nodes.size() < 2) continue;
        pins.insert(pins.end(), h.edges[e].nodes.begin(), h.edges[e].nodes.end());
        offs.push_back(pins.size());
        filteredEW.push_back(e < rawEW.size() ? rawEW[e] : h.edges[e].weight);
    }
    const auto ew = quantizeCutWeights(filteredEW, uint64_t{1} << 29);
    std::string err;
    if (auto opt = partitionHypergraphKm1(nv, offs, pins, ew, vw, C, imbalance, /*seed=*/0, /*solverThreads=*/8, err))
        return std::move(*opt);
    return solve(h, C);
}

void cutStateCones(Graph& graph, Schedule& schedule, std::size_t threads, guide::Model* model) {
    const auto hierGeom = resolveHierGeometry(schedule.simThreads, schedule.cacheGroups);
    const bool wantHier = hierGeom.has_value();
    // On larger multi-cluster pools, doubling the tail again costs more
    // replication and remote notifications than it saves in idle time.
    const unsigned slicesPerThread = schedule.cacheGroups > 1 && schedule.simThreads >= 16 ? 2 : 4;
    const auto p = wantHier
        ? hierGeom->logicalIslands
        : static_cast<uint32_t>(std::min<std::size_t>(64, slicesPerThread * schedule.simThreads));
    if (schedule.simThreads <= 1 || (!wantHier && schedule.simThreads > 64) ||
        schedule.simThreads > 256 || schedule.units.empty() ||
        schedule.demand || !graph.inoutPorts().empty()) return;

    const auto& units = schedule.units;
    const auto size = std::ranges::max(graph.operations(), {}, &OperationId::index).index + 1;
    const char* warmAssignPath = wantHier ? core::generationOption("warmstart-islands") : nullptr;
    const char* warmProfilePath = wantHier ? core::generationOption("warmstart-profile") : nullptr;
    const bool hasWarmAssign = warmAssignPath && warmAssignPath[0] != '\0';
    const bool hasWarmProfile = warmProfilePath && warmProfilePath[0] != '\0';
    const bool useGuide = wantHier && model && model->sampleCount() > 0;
    const bool hasTracedGuide = useGuide && (model->source() == guide::ModelSource::BoolDiff ||
                                             model->source() == guide::ModelSource::Profile);
    const bool isZeroTraceHier = wantHier && !hasTracedGuide && !hasWarmAssign && !hasWarmProfile;
    const bool staticL1 = isZeroTraceHier && core::generationFlag("static-predef-l1", true);
    const bool staticL2 = staticL1 && core::generationFlag("static-predef-l2", true);
    const bool useLegacyGuideCosts = useGuide && !staticL1;
    std::shared_ptr<StaticPredefModel> staticModel;
    std::shared_ptr<StaticPredefModel> observer;
    if (wantHier && core::generationFlag("static-predef-observe")) {
        observer = std::make_shared<StaticPredefModel>();
        observer->w2Activity = true;
        observer->shared.resize(size);
        observer->uncertain.resize(size);
        observer->observedDepth.resize(size);
        auto observed = buildStaticFeatures(graph, schedule, size, *observer);
        evaluateStaticActivity(graph, schedule, size, observed, *observer);
    }
    StaticPlacement placement;
    if (staticL1) {
        staticModel = std::make_shared<StaticPredefModel>();
        const bool w2 = staticL2 && !core::generationOption("warmstart-allow-coloc") &&
            !core::generationOption("warmstart-max-export-growth") && !core::generationOption("warmstart-max-moves") &&
            !core::generationOption("warmstart-max-oprep-growth") && !core::generationOption("warmstart-max-rbits-growth") &&
            !core::generationOption("warmstart-target-ratio-pct");
        // Activity and live-first refinement remain opt-in until the
        // traffic and peak-commit promotion checks pass across cuts.
        staticModel->w2Activity = w2 && core::generationFlag("static-predef-w2-activity", false);
        staticModel->w2Refine = w2 && core::generationFlag("static-predef-w2-refine", false);
        staticModel->w2Split = w2 && core::generationFlag("static-predef-w2-split", false);
        placement.features = buildStaticFeatures(graph, schedule, size, *staticModel);
        if (staticL2) evaluateStaticActivity(graph, schedule, size, placement.features, *staticModel);
        if (staticModel->w2Split) {
            uint64_t body = 0, live = 0;
            for (auto op : units) {
                body += staticModel->bodyQ[op.index];
                live += staticModel->liveQ[op.index];
            }
            staticModel->splitScale = std::clamp(double(live) / std::max<uint64_t>(1, body), 0.125, 1.0);
        }
        placement.readState.assign(size, none);
    }
    guide::RepCutScenarioTable scenTbl;
    std::vector<uint32_t> opToUnitIdx;
    if (useLegacyGuideCosts) {
        guide::RepCutCostOptions repOpts;
        repOpts.scenarios = 96;
        const bool physAux = [] {
            if (const char* v = core::generationOption("repcut-phys-aux"); v && v[0] != '\0')
                return std::string_view(v) != "0";
            return true;
        }();
        repOpts.physicalNotifications = physAux;
        repOpts.provisionalCover = physAux;
        repOpts.siliconCalibration = true;
        scenTbl = model->buildRepCutScenarioTable(graph, units, repOpts);
        opToUnitIdx.assign(size, none);
        for (std::size_t ui = 0; ui < units.size(); ++ui)
            opToUnitIdx[units[ui].index] = static_cast<uint32_t>(ui);
    }

    Indices state(size, none), vertex(size, none), parent, producer(size, none), cost(size), statCost(size);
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
        if (staticL1) {
            statCost[i] = staticModel->bodyQ[i];
            cost[i] = (4ULL * staticModel->liveQ[i] + statCost[i] + 2) / 5;
            if (isRead(kind)) placement.readState[i] = stateDeclaration(graph, op).index;
        } else {
            const uint32_t statSz = guide::estimateEmissionSize(kind, guide::emissionSizeWidth(graph, op)).value_or(1);
            statCost[i] = statSz;
            if (useLegacyGuideCosts && opToUnitIdx[i] < scenTbl.opLiveBlend.size()) {
                const double lv = scenTbl.estimatedLiveCost(opToUnitIdx[i]);
                cost[i] = (lv > 1e-6)
                    ? static_cast<uint32_t>(std::min<uint64_t>(
                          UINT32_MAX / 4, std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(lv * 256.0)))))
                    : 0u;
            } else {
                cost[i] = statSz;
            }
        }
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
        if (observer) {
            auto& depth = observer->observedDepth[i];
            for (auto d : inputs[i]) depth = std::max(depth, observer->observedDepth[d]);
            depth += observer->liveQ[i];
        }
        if (staticL1) {
            auto& f = placement.features;
            uint64_t depth = 0, liveDepth = 0;
            for (auto d : inputs[i]) {
                depth = std::max(depth, f.depthQ[d]);
                liveDepth = std::max(liveDepth, f.liveDepthQ[d]);
            }
            f.depthQ[i] = depth + statCost[i];
            f.liveDepthQ[i] = liveDepth + staticModel->liveQ[i];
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

    // Phase-8 P8C-1a: Structural Giant-Array Hard DSU Guard (with Astra §3.3 Gamma <= 0.85 admission guard).
    std::vector<uint8_t> protectedGiantDecl(size, 0u);
    if (wantHier) {
        uint64_t noCutBits = uint64_t{1} << 20; // 1 Mibit default
        if (const char* v = core::generationOption("array-no-cut-bits"); v && v[0] != '\0') {
            char* end = nullptr;
            const unsigned long long parsed = std::strtoull(v, &end, 10);
            if (end != v && *end == '\0') noCutBits = static_cast<uint64_t>(parsed);
        }
        if (noCutBits > 0) {
            std::vector<std::pair<uint64_t, uint32_t>> giantDecls;
            std::vector<uint8_t> isGiantDecl(size, 0u);
            std::vector<std::pair<uint64_t, uint32_t>> multiPort;
            for (auto op : graph.operations()) {
                if (state[op.index] == none) continue;
                const auto lt = dialect::grh::stateLogicalType(graph, op);
                if (!lt.shape.empty() && static_cast<uint64_t>(lt.width) >= noCutBits) {
                    giantDecls.emplace_back(static_cast<uint64_t>(lt.width), op.index);
                    isGiantDecl[op.index] = 1u;
                } else if (staticL1 && !lt.shape.empty() && staticModel->writerCount(op) >= 64 &&
                           storageBytesOf(lt) >= 4096) {
                    multiPort.emplace_back(lt.width, op.index);
                }
            }
            if (staticL1) {
                std::ranges::sort(giantDecls, std::greater{});
                // A saturated array read has no KM1 edge. Try tying large,
                // multi-port arrays to their readers after genuine giants,
                // with a tighter load bound for these optional unions.
                const auto giants = giantDecls.size();
                std::ranges::sort(multiPort, std::greater{});
                giantDecls.insert(giantDecls.end(), multiPort.begin(), multiPort.end());
                if (!giantDecls.empty())
                    placement.admitGiants(schedule, p, statCost, inputs, vertex, outputs, giantDecls,
                                          state, parent, protectedGiantDecl, giants);
            } else if (!giantDecls.empty()) {
                std::ranges::sort(giantDecls, std::greater{});
                // Helper: evaluate Gamma = max_comp(W_comp) / (W_total / I) for a trial parent DSU.
                auto evalGamma = [&](const Indices& trialP) -> double {
                    Indices tp = trialP;
                    auto tFind = [&](uint32_t x) {
                        while (x != tp[x]) x = tp[x] = tp[tp[x]];
                        return x;
                    };
                    std::vector<uint64_t> compW(tp.size(), 0);
                    uint64_t totW = 0;
                    for (auto op : units) {
                        if (vertex[op.index] != none) {
                            const uint64_t w = useLegacyGuideCosts ? static_cast<uint64_t>(cost[op.index]) : uint64_t{64};
                            compW[tFind(vertex[op.index])] += w;
                            totW += w;
                        }
                    }
                    if (totW == 0) return 0.0;
                    const uint64_t mx = *std::ranges::max_element(compW);
                    return (double(mx) * double(p)) / double(totW);
                };
                auto applyMask = [&](const std::vector<uint8_t>& activeMask, Indices& outP) {
                    outP = parent;
                    auto tFind = [&](uint32_t x) {
                        while (x != outP[x]) x = outP[x] = outP[outP[x]];
                        return x;
                    };
                    auto tTie = [&](uint32_t a, uint32_t b) {
                        if (a == none) return b;
                        if (b == none) return a;
                        a = tFind(a); b = tFind(b);
                        return outP[std::max(a, b)] = std::min(a, b);
                    };
                    Indices arrTok(size, none);
                    for (auto op : units) {
                        const uint32_t i = op.index;
                        uint32_t tok = none;
                        if (isRead(graph.opKind(op))) {
                            const auto decl = stateDeclaration(graph, op);
                            if (decl.index < size && activeMask[decl.index])
                                tok = state[decl.index];
                        }
                        for (uint32_t d : inputs[i])
                            tok = tTie(tok, arrTok[d]);
                        if (vertex[i] != none)
                            tTie(vertex[i], tok);
                        arrTok[i] = tok;
                    }
                    for (auto [v, i] : outputs)
                        tTie(v, arrTok[i]);
                };

                const double baseGamma = evalGamma(parent);
                const double gammaLimit = std::max(0.85, baseGamma * 1.05);
                Indices trialP;
                applyMask(isGiantDecl, trialP);
                double gamma = evalGamma(trialP);
                std::size_t admitted = giantDecls.size();
                if (gamma <= gammaLimit) {
                    parent.swap(trialP);
                    protectedGiantDecl = isGiantDecl;
                } else {
                    // Greedily admit largest protected arrays that keep Gamma <= gammaLimit.
                    std::vector<uint8_t> kept(size, 0u);
                    admitted = 0;
                    gamma = baseGamma;
                    for (auto [bits, declIdx] : giantDecls) {
                        (void)bits;
                        kept[declIdx] = 1u;
                        applyMask(kept, trialP);
                        const double g2 = evalGamma(trialP);
                        if (g2 <= gammaLimit) {
                            gamma = g2;
                            ++admitted;
                        } else {
                            kept[declIdx] = 0u;
                        }
                    }
                    if (admitted > 0) {
                        applyMask(kept, trialP);
                        parent.swap(trialP);
                        protectedGiantDecl = kept;
                    }
                }
                if (core::generationFlag("mtask-debug")) {
                    std::fprintf(stderr,
                                 "[mtask-dbg-hier-array-guard] protected=%zu/%zu Gamma=%.3f\n",
                                 admitted, giantDecls.size(), gamma);
                }
            }
        }
    }
    Indices remap(parent.size());
    HyperGraph h;
    for (uint32_t i = 0; i < parent.size(); ++i) {
        if (root(i) == i) {
            remap[i] = h.nodeWeights.size();
            h.nodeWeights.push_back(0);
        } else remap[i] = remap[root(i)];
    }
    if (h.nodeWeights.size() < 2 && !wantHier) return;
    std::vector<uint64_t> rawNodeW(h.nodeWeights.size(), 0);
    std::vector<Indices> roots(h.nodeWeights.size());
    if (staticL1) {
        placement.vertices.resize(roots.size());
        placement.declToSid.assign(size, none);
        for (auto op : graph.operations()) {
            if (state[op.index] == none) continue;
            placement.declToSid[op.index] = static_cast<uint32_t>(placement.states.size());
            auto& info = placement.states.emplace_back();
            const auto type = dialect::grh::stateLogicalType(graph, op);
            info.writerCount = staticModel->writerCount(op);
            static_cast<StaticStatePrice&>(info) =
                priceStaticState(type, info.writerCount, staticModel->stateToggleRate(op));
            info.decl = op;
            info.bits = type.width;
            info.ownerVertex = remap[state[op.index]];
            info.protectedGiant = protectedGiantDecl[op.index];
            if (info.protectedGiant) placement.vertices[info.ownerVertex].pinned = true;
        }
        placement.readers.resize(placement.states.size());
        placement.readersSat.resize(placement.states.size());
    }
    for (auto op : units) if (vertex[op.index] != none) {
        auto v = remap[vertex[op.index]];
        if (staticL1) {
            rawNodeW[v] += cost[op.index];
            placement.accumulate(*staticModel, op.index, std::span(&v, 1));
        } else {
            const uint64_t w = useLegacyGuideCosts ? static_cast<uint64_t>(cost[op.index]) : uint64_t{64};
            rawNodeW[v] += w;
            h.nodeWeights[v] += static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX / 8, w));
        }
        roots[v].push_back(op.index);
        for (auto d : inputs[op.index]) users[d].push_back(v);
    }
    for (auto [v, i] : outputs) {
        const auto rv = remap[v];
        roots[rv].push_back(i);
        users[i].push_back(rv);
        rawNodeW[rv] += staticL1 ? 256 : 64;
        if (!staticL1) h.nodeWeights[rv] += 64;
    }
    std::unordered_map<Indices, uint64_t, KeyHash> weights;
    std::vector<const Indices*> consumerSets;
    if (staticModel && staticModel->w2Refine) consumerSets.resize(size);
    std::vector<bool> saturated(size);
    const std::size_t satCap = (staticL1 || useLegacyGuideCosts) ? 128u : 64u;
    const std::size_t dedupCap = (staticL1 || useLegacyGuideCosts) ? 512u : 256u;
    for (auto op : std::views::reverse(units)) {
        const auto i = op.index;
        if (vertex[i] != none) continue;
        auto& dst = users[i];
        unique(dst);
        saturated[i] = saturated[i] || dst.size() > satCap;
        if (observer) observer->shared[i] = saturated[i] || dst.size() > 1;
        if (staticL1) {
            if (saturated[i]) {
                ++placement.satOps;
                placement.satMass += statCost[i];
            } else if (!dst.empty()) {
                const auto base = cost[i] / dst.size(), rem = cost[i] % dst.size();
                for (std::size_t j = 0; j < dst.size(); ++j) rawNodeW[dst[j]] += base + (j < rem);
                placement.accumulate(*staticModel, i, dst);
                if (dst.size() > 1) {
                    auto edge = weights.try_emplace(dst, 0).first;
                    edge->second += (3ULL * cost[i] + statCost[i] + 2) / 4;
                    if (!consumerSets.empty()) consumerSets[i] = &edge->first;
                }
            }
            // Saturation suppresses the KM1 edge only. Keep exact read membership for refinement.
            auto& sid = placement.readState[i];
            if (sid != none) sid = placement.declToSid[sid];
            if (sid != none && !placement.readersSat[sid]) {
                auto& pins = placement.readers[sid];
                if (!saturated[i]) pins.insert(pins.end(), dst.begin(), dst.end());
                if (pins.size() > satCap) unique(pins);
                placement.readersSat[sid] = saturated[i] || pins.size() > satCap;
            }
        } else if (!saturated[i] && !dst.empty()) {
            const uint64_t opLiveW = useLegacyGuideCosts ? static_cast<uint64_t>(cost[i]) : uint64_t{1};
            const uint64_t opEdgeW = useLegacyGuideCosts ? std::max<uint64_t>(statCost[i], opLiveW) : uint64_t{1};
            for (auto n : dst) {
                const uint64_t addW = useLegacyGuideCosts ? (opLiveW / dst.size()) : (64 / dst.size());
                rawNodeW[n] += addW;
                h.nodeWeights[n] += static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX / 8, addW));
            }
            if (dst.size() > 1) weights[dst] += opEdgeW;
            if (isRead(graph.opKind(op))) {
                const auto decl = stateDeclaration(graph, op);
                if (state[decl.index] != none) {
                    auto pins = dst;
                    pins.push_back(remap[state[decl.index]]);
                    unique(pins);
                    if (pins.size() > 1) {
                        uint64_t sw = 1;
                        const auto lt = dialect::grh::stateLogicalType(graph, decl);
                        if (useLegacyGuideCosts) {
                            const double tr = model->stateToggleRatePerCycle(decl);
                            const uint64_t bytes = storageBytesOf(lt);
                            if (lt.shape.empty()) {
                                sw = std::max<uint64_t>(4, static_cast<uint64_t>(std::llround(tr * double(bytes) * 128.0 + 4.0)));
                            } else {
                                const uint64_t numLines = (bytes + 63) / 64;
                                const uint64_t leafBytes = std::max<uint64_t>(1, (static_cast<uint64_t>(lt.leafWidth()) + 7) / 8);
                                const uint64_t activeBytes = std::min<uint64_t>(bytes, std::max<uint64_t>(64, leafBytes * 4));
                                const double price = tr * double(activeBytes) * 128.0 +
                                                     256.0 * std::log2(1.0 + double(numLines)) +
                                                     64.0 * double(bytes / 4096) + 4.0;
                                sw = std::clamp<uint64_t>(static_cast<uint64_t>(std::llround(price)),
                                                          4u, static_cast<uint64_t>(UINT32_MAX / 16));
                            }
                        } else {
                            sw = 1 + std::min<uint64_t>(16, lt.width / 64);
                        }
                        weights[pins] += sw;
                    }
                }
            }
        }
        for (auto d : inputs[i]) {
            if (saturated[i]) saturated[d] = true;
            else if (!saturated[d]) {
                auto& x = users[d];
                x.insert(x.end(), dst.begin(), dst.end());
                if (x.size() > dedupCap) {
                    unique(x);
                    saturated[d] = x.size() > satCap;
                }
            }
        }
        Indices{}.swap(dst);
    }
    users.clear();
    if (staticL1) {
        for (uint32_t v = 0; v < roots.size(); ++v) {
            h.nodeWeights[v] = static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX / 8, rawNodeW[v]));
            auto& info = placement.vertices[v];
            for (auto i : roots[v]) {
                info.depth = std::max(info.depth, placement.features.depthQ[i]);
                info.liveDepth = std::max(info.liveDepth, placement.features.liveDepthQ[i]);
            }
        }
        if (staticModel->w2Refine) {
            placement.units = units;
            placement.liveMegas(*staticModel, p, hierGeom->lanesPerIsland, consumerSets, inputs);
            std::vector<const Indices*>{}.swap(consumerSets);
        } else placement.detectMega(p, staticModel->activityEnabled);
        // The refiner only needs depth and width stress after vertex scoring.
        auto& f = placement.features;
        Indices{}.swap(f.opCodeUnits);
        std::vector<uint8_t>{}.swap(f.opLimbHeavy);
        std::vector<uint8_t>{}.swap(f.opIndexed);
        if (!staticModel->w2Refine) std::vector<uint64_t>{}.swap(f.liveDepthQ);
        for (uint32_t sid = 0; sid < placement.states.size(); ++sid) {
            auto& pins = placement.readers[sid];
            if (placement.readersSat[sid]) continue;
            const auto& info = placement.states[sid];
            pins.push_back(info.ownerVertex);
            unique(pins);
            if (pins.size() < 2) continue;
            const auto denom = std::max<std::size_t>(1, std::min<std::size_t>(p - 1, pins.size() - 1));
            const uint64_t sw = (info.isArray && info.bytes >= 512 ? 2 : 1) * info.p3Q
                              + info.locQ + (info.p2Q + denom / 2) / denom;
            // A scalar transfer shares a cache line and a notification with
            // adjacent states. Preserve a much higher price for copied arrays.
            const uint64_t sharing = info.isArray ? 1 : 8;
            weights[pins] += std::clamp<uint64_t>((sw + sharing / 2) / sharing, 1, UINT32_MAX / 16);
        }
    }
    std::vector<uint64_t> rawEdgeW;
    h.edges.reserve(weights.size());
    rawEdgeW.reserve(weights.size());
    std::vector<std::pair<Indices, uint64_t>> sortedEdges(weights.begin(), weights.end());
    weights.clear();
    std::ranges::sort(sortedEdges, {}, [](const auto& kv) { return kv.first; });
    for (auto& [nodes, w] : sortedEdges) {
        h.edges.push_back({std::move(nodes), static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX / 8, w))});
        rawEdgeW.push_back(w);
    }
    sortedEdges.clear();

    bool usedWarmStart = false;
    std::vector<double> islandBlendP1;

    Indices part;
    if (wantHier && (p == 1 || h.nodeWeights.size() < p)) {
        part.resize(h.nodeWeights.size());
        if (p > 1) std::iota(part.begin(), part.end(), 0u);
    } else if (wantHier && hasWarmAssign) {
        std::ifstream fin(warmAssignPath);
        if (!fin)
            throw std::runtime_error(std::string("Failed to open -gen-warmstart-islands: ") + warmAssignPath);
        std::unordered_map<std::string, uint32_t> symToIsl;
        std::unordered_map<std::string, uint32_t> opSymToIsl;
        std::unordered_map<std::string, uint32_t> valSymToIsl;
        std::unordered_map<uint32_t, uint32_t> vertIdxToIsl;
        std::string line;
        bool sawHeader = false;
        while (std::getline(fin, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (line[0] == '#') {
                std::istringstream hdr(line);
                std::string tag;
                hdr >> tag;
                if (tag == "#GrhIslandAssign01") {
                    sawHeader = true;
                } else if (tag == "#islands") {
                    uint64_t fileIslands = 0;
                    if (!(hdr >> fileIslands) || fileIslands != p) {
                        throw std::runtime_error("-gen-warmstart-islands #islands (" +
                                                 std::to_string(fileIslands) + ") != active islands (" +
                                                 std::to_string(p) + ")");
                    }
                }
                continue;
            }
            std::string sym;
            uint32_t isl = 0;
            const auto tab = line.find('\t');
            if (tab != std::string::npos) {
                sym = line.substr(0, tab);
                const auto rest = std::string_view(line).substr(tab + 1);
                const auto [ptr, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), isl);
                if (ec != std::errc{} || ptr != rest.data() + rest.size())
                    throw std::runtime_error("Invalid island index in -gen-warmstart-islands: " + line);
            } else {
                std::istringstream ls(line);
                if (!(ls >> sym >> isl)) continue;
            }
            if (isl >= p)
                throw std::runtime_error("Out-of-range island id (" + std::to_string(isl) +
                                         ") in -gen-warmstart-islands (active islands=" + std::to_string(p) + ")");
            if (sym.starts_with("@OP:")) opSymToIsl[sym.substr(4)] = isl;
            else if (sym.starts_with("@VAL:")) valSymToIsl[sym.substr(5)] = isl;
            else if (sym.starts_with("@V:")) {
                uint32_t vid = 0;
                const auto s = std::string_view(sym).substr(3);
                const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), vid);
                if (ec == std::errc{} && ptr == s.data() + s.size()) vertIdxToIsl[vid] = isl;
            } else {
                symToIsl[std::move(sym)] = isl;
            }
        }
        (void)sawHeader;
        const std::size_t nVerts = h.nodeWeights.size();
        part.assign(nVerts, none);
        std::vector<std::vector<uint32_t>> votes(nVerts, std::vector<uint32_t>(p, 0u));
        std::size_t matchedStates = 0, totalStates = 0, matchedNonState = 0;
        for (auto op : graph.operations()) {
            if (state[op.index] == none) continue;
            ++totalStates;
            const auto sym = graph.symbolText(graph.operationSymbol(op));
            if (sym.empty()) continue;
            if (const auto it = symToIsl.find(std::string(sym)); it != symToIsl.end()) {
                ++votes[remap[state[op.index]]][it->second];
                ++matchedStates;
            }
        }
        std::vector<uint64_t> assignedW(p, 0);
        for (std::size_t v = 0; v < nVerts; ++v) {
            uint32_t bestC = none, bestCnt = 0;
            for (uint32_t c = 0; c < p; ++c) {
                if (votes[v][c] > bestCnt) {
                    bestCnt = votes[v][c];
                    bestC = c;
                }
            }
            if (bestC != none) {
                part[v] = bestC;
                assignedW[bestC] += rawNodeW[v];
            }
        }
        if (!opSymToIsl.empty() || !valSymToIsl.empty() || !vertIdxToIsl.empty()) {
            std::vector<OperationId> opByIndex(size);
            for (auto op : units) opByIndex[op.index] = op;
            for (std::size_t v = 0; v < nVerts; ++v) {
                if (part[v] != none) continue;
                uint32_t hit = none;
                for (uint32_t opIdx : roots[v]) {
                    if (opIdx >= size || !opByIndex[opIdx]) continue;
                    const auto op = opByIndex[opIdx];
                    if (!opSymToIsl.empty()) {
                        const auto sym = graph.symbolText(graph.operationSymbol(op));
                        if (!sym.empty()) {
                            if (const auto it = opSymToIsl.find(std::string(sym)); it != opSymToIsl.end()) {
                                hit = it->second;
                                break;
                            }
                        }
                    }
                    if (!valSymToIsl.empty()) {
                        for (auto res : graph.opResults(op)) {
                            const auto vsym = graph.symbolText(graph.valueSymbol(res));
                            if (!vsym.empty()) {
                                if (const auto it = valSymToIsl.find(std::string(vsym)); it != valSymToIsl.end()) {
                                    hit = it->second;
                                    break;
                                }
                            }
                        }
                        if (hit != none) break;
                    }
                }
                if (hit == none && !vertIdxToIsl.empty()) {
                    if (const auto it = vertIdxToIsl.find(static_cast<uint32_t>(v)); it != vertIdxToIsl.end())
                        hit = it->second;
                }
                if (hit != none) {
                    part[v] = hit;
                    assignedW[hit] += rawNodeW[v];
                    ++matchedNonState;
                }
            }
        }
        const auto incWarm = incident(h);
        for (std::size_t v = 0; v < nVerts; ++v) {
            if (part[v] != none) continue;
            std::vector<uint64_t> eScore(p, 0);
            uint64_t bestScore = 0;
            uint32_t bestC = none;
            for (auto e : incWarm[v]) {
                const uint64_t ew = e < rawEdgeW.size() ? rawEdgeW[e] : h.edges[e].weight;
                for (auto u : h.edges[e].nodes) {
                    if (part[u] != none) {
                        eScore[part[u]] += ew;
                        if (eScore[part[u]] > bestScore) {
                            bestScore = eScore[part[u]];
                            bestC = part[u];
                        }
                    }
                }
            }
            if (bestC == none) {
                bestC = static_cast<uint32_t>(
                    std::min_element(assignedW.begin(), assignedW.end()) - assignedW.begin());
            }
            part[v] = bestC;
            assignedW[bestC] += rawNodeW[v];
        }
        usedWarmStart = true;
        std::fprintf(stderr, "[mtask-dbg-warmstart-load] file=%s matchedStates=%zu/%zu matchedNonState=%zu verts=%zu\n",
                     warmAssignPath, matchedStates, totalStates, matchedNonState, nVerts);
    } else if (wantHier) {
        const auto start = staticL1 ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};
        // Exact closure refinement can absorb some initial imbalance.
        part = solveKm1Outer(h, rawNodeW, rawEdgeW, p, staticL1 ? 0.04 : 0.03);
        if (staticL1) placement.km1Ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
    } else {
        part = solve(h, p);
    }
    Closures closure(inputs, cost, roots, part, p);
    if (staticL1) {
        placement.units = units;
        const auto stats = closure.refineStatic(part, h, placement, *staticModel, hierGeom->lanesPerIsland);
        if (core::generationFlag("mtask-debug"))
            logStaticPlacement(schedule, h, part, placement, *staticModel, *hierGeom, stats, useGuide);
    } else if (wantHier && hasWarmProfile) {
        const bool shadowCost = core::generationFlag("repcut-shadow-cost", true);
        const uint64_t p3ByteCap = shadowCost ? uint64_t{16384} : uint64_t{1024};
        const std::size_t nRoots = h.nodeWeights.size();
        std::vector<uint32_t> declToTracked(size, none);
        std::vector<std::vector<uint32_t>> rootOwnedStates(nRoots);
        std::vector<uint64_t> stateBitWidth;
        std::vector<uint64_t> stateBytes;
        std::vector<double> stateP2Weight;
        std::vector<double> stateP3Weight;
        std::vector<uint8_t> stateNoNewExport;
        std::vector<uint32_t> stateWriteOps;
        std::vector<uint8_t> pinnedVertex(nRoots, 0u);
        std::vector<uint32_t> topoOps;
        topoOps.reserve(units.size());
        for (auto op : units) topoOps.push_back(op.index);
        std::unordered_map<std::string, uint32_t> symToVert;
        std::vector<std::string> vertexSymbol(nRoots);
        for (uint32_t i = 0; i < size; ++i)
            if (protectedGiantDecl[i] && state[i] != none)
                pinnedVertex[remap[state[i]]] = 1u;
        for (auto op : graph.operations()) {
            const uint32_t i = op.index;
            if (state[i] == none) continue;
            const uint32_t sid = static_cast<uint32_t>(stateBitWidth.size());
            declToTracked[i] = sid;
            const uint32_t rv = remap[state[i]];
            rootOwnedStates[rv].push_back(sid);
            const auto lt = dialect::grh::stateLogicalType(graph, op);
            stateBitWidth.push_back(lt.width);
            stateBytes.push_back(storageBytesOf(lt));
            stateWriteOps.push_back(0u);
            const auto sym = graph.symbolText(graph.operationSymbol(op));
            if (!sym.empty()) {
                symToVert.emplace(std::string(sym), rv);
                if (vertexSymbol[rv].empty()) vertexSymbol[rv] = std::string(sym);
            }
        }
        std::vector<uint32_t> opReadState(size, none);
        for (auto op : units) {
            const auto kind = graph.opKind(op);
            if (isRead(kind)) {
                const auto decl = stateDeclaration(graph, op);
                if (decl.index < size) opReadState[op.index] = declToTracked[decl.index];
            } else if (isWrite(kind)) {
                const auto decl = stateDeclaration(graph, op);
                if (decl.index < size && declToTracked[decl.index] != none)
                    ++stateWriteOps[declToTracked[decl.index]];
            } else if (vertex[op.index] != none) {
                // Preserve the assignment file's non-state hierarchy for batching.
                auto& sym = vertexSymbol[remap[vertex[op.index]]];
                if (sym.empty()) {
                    const auto name = graph.symbolText(graph.operationSymbol(op));
                    if (!name.empty()) sym = "@OP:" + std::string(name);
                }
            }
        }
        const std::size_t numTrackedStates = stateBitWidth.size();
        stateP2Weight.assign(numTrackedStates, 1.0);
        stateP3Weight.assign(numTrackedStates, 1.0);
        stateNoNewExport.assign(numTrackedStates, 0u);
        for (auto op : graph.operations()) {
            const uint32_t i = op.index;
            if (state[i] == none || declToTracked[i] == none) continue;
            const uint32_t sid = declToTracked[i];
            const auto lt = dialect::grh::stateLogicalType(graph, op);
            const bool isArr = !lt.shape.empty();
            const uint64_t bytes = storageBytesOf(lt);
            const double tr = useLegacyGuideCosts ? model->stateToggleRatePerCycle(op) : 0.1;
            const uint32_t nW = std::max<uint32_t>(1, stateWriteOps[sid]);
            if (isArr) {
                const uint64_t effB = std::min<uint64_t>(bytes, 8192);
                stateP2Weight[sid] = 24.0 + 0.5 * double(nW) + double(effB) / 16.0 +
                                     tr * (32.0 + double(nW) * 0.5 + double(effB) * 0.25);
                stateP3Weight[sid] = 0.5 + double(std::min<uint64_t>(bytes, uint64_t{32768})) / 4096.0 +
                                     tr * 8.0 * (1.0 + double(std::min<uint64_t>(bytes, p3ByteCap)) / 64.0);
                if (nW >= 128 || bytes >= 8192) stateNoNewExport[sid] = 1u;
            } else {
                stateP2Weight[sid] = 1.0 + tr * 8.0;
                stateP3Weight[sid] = 0.25 + tr * 8.0 * (1.0 + double(bytes) / 64.0);
            }
        }

        Closures::WarmStartContext wctx;
        wctx.lanesPerIsland = hierGeom->lanesPerIsland;
        wctx.baseUnitCount = std::max<std::size_t>(1, units.size());
        wctx.islP1.assign(p, {});
        wctx.islSum.assign(p, {});
        wctx.vertexTick.assign(nRoots, {});
        wctx.vertexSymbol = std::move(vertexSymbol);
        wctx.pinnedVertex = pinnedVertex;
        wctx.opReadState = opReadState;
        wctx.rootOwnedStates = rootOwnedStates;
        wctx.stateBitWidth = stateBitWidth;
        wctx.stateBytes = stateBytes;
        wctx.stateP2Weight = stateP2Weight;
        wctx.stateP3Weight = stateP3Weight;
        wctx.stateNoNewExport = stateNoNewExport;
        wctx.topoOps = topoOps;
        wctx.numTrackedStates = numTrackedStates;
        wctx.maxOpRepGrowthExplicit = core::generationOption("warmstart-max-oprep-growth") != nullptr;
        wctx.maxExportGrowthExplicit = core::generationOption("warmstart-max-export-growth") != nullptr;
        wctx.maxRemoteBitsGrowthExplicit = core::generationOption("warmstart-max-rbits-growth") != nullptr;
        wctx.maxMovedVerticesExplicit = core::generationOption("warmstart-max-moves") != nullptr;
        wctx.maxOpRepGrowth = core::generationFraction("warmstart-max-oprep-growth", 0.015);
        wctx.maxExportGrowth = core::generationFraction("warmstart-max-export-growth", 0.025);
        wctx.maxRemoteBitsGrowth = core::generationFraction("warmstart-max-rbits-growth", 0.20);
        wctx.targetRatio = double(core::generationSize("warmstart-target-ratio-pct", 106)) / 100.0;
        wctx.maxMovedVertices = core::generationSize("warmstart-max-moves", 8000);
        wctx.allowExportColoc = core::generationFlag("warmstart-allow-coloc", true);

        std::ifstream pf(warmProfilePath);
        if (!pf)
            throw std::runtime_error(std::string("Failed to open -gen-warmstart-profile: ") + warmProfilePath);
        std::string line;
        bool hasIslRows = false;
        std::size_t matchedStateRows = 0;
        while (std::getline(pf, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (line[0] == '#') {
                std::istringstream hs(line);
                std::string tag;
                if (!(hs >> tag)) continue;
                if (tag == "#islands") {
                    uint64_t fileIslands = 0;
                    if (!(hs >> fileIslands) || fileIslands != p) {
                        throw std::runtime_error("-gen-warmstart-profile #islands (" +
                                                 std::to_string(fileIslands) + ") != active islands (" +
                                                 std::to_string(p) + ")");
                    }
                } else if (tag == "#workloads") {
                    std::size_t nw = 1;
                    if (!(hs >> nw) || nw == 0 || nw > Closures::kMaxWarmWorkloads) {
                        throw std::runtime_error("-gen-warmstart-profile #workloads must be in 1..8");
                    }
                    wctx.numWorkloads = nw;
                    double wSum = 0.0;
                    for (std::size_t k = 0; k < nw; ++k) {
                        double wk = 1.0;
                        if (hs >> wk) {
                            if (!std::isfinite(wk) || wk < 0.0)
                                throw std::runtime_error("-gen-warmstart-profile contains invalid workload weight");
                            wctx.wlWeights[k] = wk;
                        } else {
                            wctx.wlWeights[k] = 1.0;
                        }
                        wSum += wctx.wlWeights[k];
                    }
                    if (wSum <= 1e-12)
                        throw std::runtime_error("-gen-warmstart-profile workload weights sum to zero");
                    for (std::size_t k = 0; k < nw; ++k) wctx.wlWeights[k] /= wSum;
                }
                continue;
            }
            if (line.size() >= 2 && line[0] == 'I' && (line[1] == '\t' || line[1] == ' ')) {
                std::istringstream ls(line.substr(2));
                uint32_t isl = 0;
                if (!(ls >> isl) || isl >= p)
                    throw std::runtime_error("Invalid island index in -gen-warmstart-profile: " + line);
                const std::size_t nw = wctx.numWorkloads;
                for (std::size_t k = 0; k < nw; ++k) {
                    double v = 0.0;
                    if (!(ls >> v) || !std::isfinite(v) || v < 0.0)
                        throw std::runtime_error("Invalid p1_max value in -gen-warmstart-profile: " + line);
                    wctx.islP1[isl][k] = v;
                }
                for (std::size_t k = 0; k < nw; ++k) {
                    double v = 0.0;
                    if (!(ls >> v) || !std::isfinite(v) || v < 0.0)
                        throw std::runtime_error("Invalid task_sum value in -gen-warmstart-profile: " + line);
                    wctx.islSum[isl][k] = v;
                }
                hasIslRows = true;
            } else if (line.size() >= 2 && line[0] == 'S' && (line[1] == '\t' || line[1] == ' ')) {
                const auto tab1 = line.find('\t', 2);
                if (tab1 == std::string::npos) continue;
                const std::string sym = line.substr(2, tab1 - 2);
                const auto it = symToVert.find(sym);
                if (it == symToVert.end()) continue;
                std::istringstream ls(line.substr(tab1 + 1));
                const std::size_t nw = wctx.numWorkloads;
                for (std::size_t k = 0; k < nw; ++k) {
                    double v = 0.0;
                    if (!(ls >> v) || !std::isfinite(v) || v < 0.0)
                        throw std::runtime_error("Invalid state tick value in -gen-warmstart-profile: " + line);
                    wctx.vertexTick[it->second][k] += v;
                }
                ++matchedStateRows;
            }
        }
        if (!hasIslRows)
            throw std::runtime_error("-gen-warmstart-profile requires at least one island ('I') row");
        // If state-level ticks are sparse or omitted, distribute residual island task_sum by node weight.
        for (uint32_t c = 0; c < p; ++c) {
            std::array<double, Closures::kMaxWarmWorkloads> attrSum{};
            uint64_t zeroTickWeight = 0;
            for (std::size_t v = 0; v < nRoots; ++v) {
                if (part[v] != c) continue;
                bool anyPos = false;
                for (std::size_t k = 0; k < wctx.numWorkloads; ++k) {
                    attrSum[k] += wctx.vertexTick[v][k];
                    if (wctx.vertexTick[v][k] > 1e-9) anyPos = true;
                }
                if (!anyPos) zeroTickWeight += std::max<uint64_t>(1, rawNodeW[v]);
            }
            if (zeroTickWeight > 0) {
                for (std::size_t k = 0; k < wctx.numWorkloads; ++k) {
                    const double rem = std::max(0.0, wctx.islSum[c][k] - attrSum[k]);
                    if (rem <= 1e-9) continue;
                    for (std::size_t v = 0; v < nRoots; ++v) {
                        if (part[v] != c) continue;
                        if (wctx.vertexTick[v][k] > 1e-9) continue;
                        wctx.vertexTick[v][k] = rem * (double(std::max<uint64_t>(1, rawNodeW[v])) / double(zeroTickWeight));
                    }
                }
            }
        }
        std::fprintf(stderr, "[mtask-dbg-warmstart-profile] file=%s workloads=%zu matchedStates=%zu/%zu\n",
                     warmProfilePath, wctx.numWorkloads, matchedStateRows, numTrackedStates);
        // Keep measured pressure even if refinement is disabled or predicts full relief.
        for (const auto& row : wctx.islP1)
            islandBlendP1.push_back(std::inner_product(row.begin(), row.begin() + wctx.numWorkloads,
                                                       wctx.wlWeights.begin(), 0.0));
        closure.refineWarmStart(part, h, useLegacyGuideCosts ? &scenTbl : nullptr, opToUnitIdx, statCost, wctx, islandBlendP1);
    } else if (wantHier && !usedWarmStart && useLegacyGuideCosts && scenTbl.numScenarios > 0) {
        const bool cpAware = core::generationFlag("repcut-cp-aware", true);
        const bool shadowCost = core::generationFlag("repcut-shadow-cost", true);
        const uint64_t p3ByteCap = shadowCost ? uint64_t{16384} : uint64_t{1024};
        const std::size_t nRoots = h.nodeWeights.size();
        std::vector<double> rootCpVal;
        std::vector<double> rootWriterMass;
        std::vector<uint32_t> opReadState;
        std::vector<std::vector<uint32_t>> rootOwnedStates;
        std::vector<uint64_t> stateBitWidth;
        std::vector<uint64_t> stateBytes;
        std::vector<double> stateP2Weight;
        std::vector<double> stateP3Weight;
        std::vector<uint8_t> stateNoNewExport;
        std::vector<uint8_t> pinnedVertex(nRoots, 0u);
        std::vector<uint32_t> topoOps;
        std::vector<std::string> vertexSymbol(nRoots);
        std::size_t numTrackedStates = 0;
        for (uint32_t i = 0; i < size; ++i)
            if (protectedGiantDecl[i] && state[i] != none)
                pinnedVertex[remap[state[i]]] = 1u;
        if (cpAware) {
            std::vector<double> opDataDepth(size, 0.0);
            for (auto op : units) {
                const uint32_t i = op.index;
                double dIn = 0.0;
                for (uint32_t d : inputs[i]) dIn = std::max(dIn, opDataDepth[d]);
                const uint32_t ui = opToUnitIdx[i];
                const double lv = ui != none ? scenTbl.estimatedLiveCost(ui) : 0.0;
                opDataDepth[i] = dIn + lv;
            }
            rootCpVal.assign(nRoots, 0.0);
            rootWriterMass.assign(nRoots, 0.0);
            for (std::size_t v = 0; v < nRoots; ++v) {
                for (uint32_t opIdx : roots[v]) {
                    rootCpVal[v] = std::max(rootCpVal[v], opDataDepth[opIdx]);
                    const uint32_t ui = opToUnitIdx[opIdx];
                    if (ui != none) rootWriterMass[v] += scenTbl.estimatedLiveCost(ui);
                }
            }
            std::vector<uint32_t> declToTracked(size, none);
            std::vector<uint32_t> stateWriteOps;
            rootOwnedStates.resize(nRoots);
            for (auto op : graph.operations()) {
                const uint32_t i = op.index;
                if (state[i] == none) continue;
                const uint32_t sid = static_cast<uint32_t>(numTrackedStates++);
                declToTracked[i] = sid;
                const uint32_t rv = remap[state[i]];
                rootOwnedStates[rv].push_back(sid);
                stateBitWidth.push_back(dialect::grh::stateLogicalType(graph, op).width);
                stateWriteOps.push_back(0u);
                const auto sym = graph.symbolText(graph.operationSymbol(op));
                if (!sym.empty() && vertexSymbol[rv].empty())
                    vertexSymbol[rv] = std::string(sym);
            }
            opReadState.assign(size, none);
            topoOps.reserve(units.size());
            for (auto op : units) {
                topoOps.push_back(op.index);
                const auto kind = graph.opKind(op);
                if (isRead(kind)) {
                    const auto decl = stateDeclaration(graph, op);
                    if (decl.index < size) opReadState[op.index] = declToTracked[decl.index];
                } else if (isWrite(kind)) {
                    const auto decl = stateDeclaration(graph, op);
                    if (decl.index < size && declToTracked[decl.index] != none)
                        ++stateWriteOps[declToTracked[decl.index]];
                } else if (vertex[op.index] != none) {
                    const uint32_t rv = remap[vertex[op.index]];
                    if (vertexSymbol[rv].empty()) {
                        const auto sym = graph.symbolText(graph.operationSymbol(op));
                        if (!sym.empty()) vertexSymbol[rv] = std::string(sym);
                    }
                }
            }
            stateBytes.resize(numTrackedStates, 1u);
            stateP2Weight.assign(numTrackedStates, 1.0);
            stateP3Weight.assign(numTrackedStates, 1.0);
            stateNoNewExport.assign(numTrackedStates, 0u);
            for (auto op : graph.operations()) {
                const uint32_t i = op.index;
                if (state[i] == none || declToTracked[i] == none) continue;
                const uint32_t sid = declToTracked[i];
                const auto lt = dialect::grh::stateLogicalType(graph, op);
                const bool isArr = !lt.shape.empty();
                const uint64_t bytes = storageBytesOf(lt);
                const double tr = model->stateToggleRatePerCycle(op);
                stateBytes[sid] = bytes;
                const uint32_t nW = std::max<uint32_t>(1, stateWriteOps[sid]);
                if (isArr) {
                    const uint64_t effB = std::min<uint64_t>(bytes, 8192);
                    stateP2Weight[sid] = 24.0 + 0.5 * double(nW) + double(effB) / 16.0 +
                                         tr * (32.0 + double(nW) * 0.5 + double(effB) * 0.25);
                    stateP3Weight[sid] = 0.5 + double(std::min<uint64_t>(bytes, uint64_t{32768})) / 4096.0 +
                                         tr * 8.0 * (1.0 + double(std::min<uint64_t>(bytes, p3ByteCap)) / 64.0);
                    // Hard Guard: forbid newly exporting high-port (>=128p) or giant (>=8KB) arrays;
                    // mid-size arrays (<8KB) are priced accurately via stateP2Weight/stateP3Weight.
                    if (nW >= 128 || bytes >= 8192) stateNoNewExport[sid] = 1u;
                } else {
                    stateP2Weight[sid] = 1.0 + tr * 8.0;
                    stateP3Weight[sid] = 0.25 + tr * 8.0 * (1.0 + double(bytes) / 64.0);
                }
            }
        }
        Closures::RefineContext rctx;
        rctx.lanesPerIsland = hierGeom->lanesPerIsland;
        rctx.rootCpVal = rootCpVal;
        rctx.rootWriterMass = rootWriterMass;
        rctx.opReadState = opReadState;
        rctx.rootOwnedStates = rootOwnedStates;
        rctx.stateBitWidth = stateBitWidth;
        rctx.stateBytes = stateBytes;
        rctx.stateP2Weight = stateP2Weight;
        rctx.stateP3Weight = stateP3Weight;
        rctx.stateNoNewExport = stateNoNewExport;
        rctx.pinnedVertex = pinnedVertex;
        rctx.topoOps = topoOps;
        rctx.vertexSymbol = vertexSymbol;
        rctx.numTrackedStates = numTrackedStates;
        rctx.cpAware = cpAware;
        closure.refineScenarios(part, h, scenTbl, opToUnitIdx, statCost, rctx);
    } else {
        closure.refine(part, h);
    }

    std::vector<uint64_t> readers(size), traffic(p * p);
    for (auto op : units) {
        if (!isRead(graph.opKind(op))) continue;
        readers[stateDeclaration(graph, op).index] |= closure.members(op.index);
    }
    for (auto op : graph.operations()) {
        if (state[op.index] == none) continue;
        const auto a = part[remap[state[op.index]]];
        for (auto bits = readers[op.index] & ~(uint64_t{1} << a); bits; bits &= bits - 1) {
            const auto b = std::countr_zero(bits);
            const auto lt = dialect::grh::stateLogicalType(graph, op);
            // Weight physical pairing by expected active transfer + footprint (avoiding single giant-array dominance).
            uint64_t w = lt.width;
            if (staticL1) w = placement.states[placement.declToSid[op.index]].p3Q;
            else if (wantHier && useLegacyGuideCosts) {
                const double tr = model->stateToggleRatePerCycle(op);
                const uint64_t bytes = storageBytesOf(lt);
                const uint64_t effB = lt.shape.empty() ? bytes : std::min<uint64_t>(bytes, 256);
                w = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(tr * double(effB) * 1024.0 + double(effB))));
            }
            traffic[a * p + b] += w;
            traffic[b * p + a] += w;
        }
    }
    placement = {};
    Indices lane(p);
    if (wantHier) {
        const bool wantExactPair = [] {
            if (const char* v = core::generationOption("hier-pairing"); v && v[0] != '\0')
                return std::string_view(v) != "identity";
            return true;
        }();
        if (wantExactPair && !usedWarmStart && !hasWarmProfile &&
            hierGeom->islandsPerPhysicalCcd() == 2 && hierGeom->physicalCcds > 1 && p <= 16) {
            lane = solvePhysicalPairing(traffic, p);
        } else {
            std::iota(lane.begin(), lane.end(), 0u);
        }
    } else {
        lane = groupWorkers(closure.load, traffic, schedule.cacheGroups);
    }

    // Phase-9 P9C-1: Optional canonical island assignment saver (#GrhIslandAssign01).
    if (wantHier) {
        if (const char* savePath = core::generationOption("save-island-assign"); savePath && savePath[0] != '\0') {
            std::vector<std::pair<std::string, uint32_t>> rows;
            std::vector<uint8_t> hasStateVert(h.nodeWeights.size(), 0u);
            for (auto op : graph.operations()) {
                if (state[op.index] == none) continue;
                const uint32_t rv = remap[state[op.index]];
                hasStateVert[rv] = 1u;
                const auto sym = graph.symbolText(graph.operationSymbol(op));
                if (sym.empty()) continue;
                rows.emplace_back(std::string(sym), lane[part[rv]]);
            }
            // Also persist non-state vertices (DPI/external calls, output roots) via @OP:/@VAL:/@V:
            std::vector<OperationId> opByIndex(size);
            for (auto op : units) opByIndex[op.index] = op;
            std::size_t nonStateRows = 0;
            for (std::size_t v = 0; v < h.nodeWeights.size(); ++v) {
                if (hasStateVert[v]) continue;
                std::string key;
                for (uint32_t opIdx : roots[v]) {
                    if (opIdx >= size || !opByIndex[opIdx]) continue;
                    const auto op = opByIndex[opIdx];
                    const auto sym = graph.symbolText(graph.operationSymbol(op));
                    if (!sym.empty()) { key = "@OP:" + std::string(sym); break; }
                    for (auto res : graph.opResults(op)) {
                        const auto vsym = graph.symbolText(graph.valueSymbol(res));
                        if (!vsym.empty()) { key = "@VAL:" + std::string(vsym); break; }
                    }
                    if (!key.empty()) break;
                }
                if (key.empty()) key = "@V:" + std::to_string(v);
                rows.emplace_back(std::move(key), lane[part[v]]);
                ++nonStateRows;
            }
            std::ranges::sort(rows);
            std::ofstream fout(savePath);
            if (!fout)
                throw std::runtime_error(std::string("Failed to open -gen-save-island-assign: ") + savePath);
            fout << "#GrhIslandAssign01\n#islands " << p << "\n";
            for (const auto& [sym, isl] : rows)
                fout << sym << '\t' << isl << '\n';
            std::fprintf(stderr, "[mtask-dbg-warmstart-save] file=%s rows=%zu (nonState=%zu) islands=%u\n",
                         savePath, rows.size(), nonStateRows, p);
        }
    }

    auto& cut = *(schedule.stateCut = std::make_shared<StateCut>());
    cut.hierarchical = wantHier;
    cut.islandBlendP1 = std::move(islandBlendP1);
    cut.islandCount = wantHier ? hierGeom->logicalIslands : 0u;
    cut.lanesPerIsland = wantHier ? hierGeom->lanesPerIsland : 0u;
    if (wantHier) cut.geometry = *hierGeom;
    cut.operation.resize(size);
    cut.closure.resize(p);
    for (unsigned a = 0; a < p; ++a) cut.closure[lane[a]] = closure.load[a];
    for (uint32_t i = 0; i < size; ++i)
        if (state[i] != none) cut.operation[i] = lane[part[remap[state[i]]]];

    // Count exact replicas ahead of time for O(1)-amortized P7A.2 bulk clone inheritance!
    std::size_t expectedClones = 0;
    for (auto op : units) {
        const auto m = closure.members(op.index);
        if (m) expectedClones += static_cast<std::size_t>(std::popcount(m)) - 1;
    }
    if (staticModel) staticModel->reserveOps(size + expectedClones + 1);
    std::vector<guide::ClonedOpRecord> clonedRecords;
    const bool inheritGuide = useGuide && model && model->supportsCloneInheritance() && expectedClones > 0;
    if (inheritGuide)
        clonedRecords.reserve(expectedClones);

    // Preserve the original definition for observations. Replicas use the
    // already-localized operands of earlier operations in topological order.
    std::vector<Indices> copies(size);
    std::vector<ValueId> replicas;
    replicas.reserve(expectedClones);
    std::vector<OperationId> canonOrigOp(size);
    std::vector<ValueId> canonOrigRes(size);
    std::vector<OperationId> postCutOps;
    postCutOps.reserve(units.size() + expectedClones);
    for (auto op : units) {
        const auto i = op.index;
        canonOrigOp[i] = op;
        if (!graph.opResults(op).empty()) canonOrigRes[i] = graph.opResults(op).front();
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
            postCutOps.push_back(local);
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
            if (local.index >= canonOrigOp.size()) {
                canonOrigOp.resize(local.index + 1);
                canonOrigRes.resize(local.index + 1);
            }
            if (staticModel) staticModel->inherit(canonOrigOp[i], local);
            if (observer) observer->inherit(canonOrigOp[i], local);
            canonOrigOp[local.index] = op;
            canonOrigRes[local.index] = out;
            if (inheritGuide)
                clonedRecords.push_back({op, local, out, copy});
        }
    }
    cut.copies = replicas.size();

    // Phase-8 P8C-2: Selective Intra-Island Pure Critical DATA-Edge Cloning
    // Default OFF (opt-in via -gen-island-clone=1): Wave 8.2 64T ablation showed
    // +967 t/c p1 overhead from unguided static cone cloning; kept behind flag for future
    // closed-loop replay-guided cloning.
    const bool wantIslandClone = wantHier && core::generationFlag("island-clone");
    if (wantIslandClone && !postCutOps.empty()) {
        std::size_t maxConeOps = 8, maxConeDepth = 4, topKPerIsl = 32;
        double budgetFrac = 0.005;
        if (const char* v = core::generationOption("island-clone-max-ops"); v && v[0] != '\0')
            maxConeOps = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 1, 16);
        if (const char* v = core::generationOption("island-clone-max-depth"); v && v[0] != '\0')
            maxConeDepth = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 1, 8);
        if (const char* v = core::generationOption("island-clone-topk"); v && v[0] != '\0')
            topKPerIsl = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 1, 256);
        if (const char* v = core::generationOption("island-clone-budget"); v && v[0] != '\0')
            budgetFrac = std::clamp(std::strtod(v, nullptr), 0.0, 0.03);
        const std::size_t opBudget = static_cast<std::size_t>(double(units.size()) * budgetFrac);

        if (opBudget > 0) {
            if (staticModel) staticModel->reserveOps(cut.operation.size() + opBudget);
            namespace gop = dialect::grh::op;
            const std::size_t curSize = cut.operation.size();
            std::vector<uint8_t> sharedPhase(curSize, 0u);
            for (auto op : schedule.cones.event) if (op.index < curSize) sharedPhase[op.index] = 1u;
            for (auto op : schedule.cones.output) if (op.index < curSize) sharedPhase[op.index] = 1u;
            auto protectedVals = simplify::externalPortValues(graph);
            protectedVals.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
            for (const auto& fam : schedule.decodeFamilies) {
                protectedVals.insert(fam.input);
                for (const auto& row : fam.rows) protectedVals.insert(row.result);
            }

            auto cheapVal = [&](ValueId v) -> bool {
                return graph.valueType(v) == ValueType::Logic && graph.valueWidth(v) <= 64 &&
                       graph.valueShape(v).empty();
            };
            auto cheapPure = [&](OperationId op) -> bool {
                if (!op || op.index >= curSize || sharedPhase[op.index]) return false;
                if (graph.opAttrRange(op).find(decodeFamilyAttr)) return false;
                const auto kind = graph.opKind(op);
                switch (kind) {
                    case gop::assign: case gop::sliceStatic: case gop::concat:
                    case gop::bitNot: case gop::bitAnd: case gop::bitOr: case gop::bitXor: case gop::bitXnor:
                    case gop::logicNot: case gop::logicAnd: case gop::logicOr:
                    case gop::eq: case gop::ne: case gop::lt: case gop::le: case gop::gt: case gop::ge:
                    case gop::add: case gop::sub: case gop::mux:
                        break;
                    default:
                        return false;
                }
                if (operationEffect(graph, op) != OpEffect::Pure || graph.opResults(op).size() != 1)
                    return false;
                const auto args = graph.opOperands(op);
                if (args.size() > 4) return false;
                const auto res = graph.opResults(op).front();
                if (!cheapVal(res) || protectedVals.contains(res) ||
                    graph.valueIsInput(res) || graph.valueIsOutput(res) || graph.valueIsInout(res))
                    return false;
                for (auto a : args) if (!cheapVal(a)) return false;
                return true;
            };

            // Compute island-local weighted DATA critical path (opTop + opBot) in O(N).
            std::vector<double> opW(curSize, 0.0), opTop(curSize, 0.0), opBot(curSize, 0.0);
            std::vector<uint32_t> topoRank(curSize, UINT32_MAX);
            for (std::size_t idx = 0; idx < postCutOps.size(); ++idx) {
                const auto op = postCutOps[idx];
                if (op.index >= curSize) continue;
                topoRank[op.index] = static_cast<uint32_t>(idx);
                const auto orig = canonOrigOp[op.index];
                double w = 1.0;
                if (staticModel) w = staticModel->liveTicks(orig);
                else if (useLegacyGuideCosts && orig && orig.index < opToUnitIdx.size() && opToUnitIdx[orig.index] != none)
                    w = std::max(0.01, scenTbl.estimatedLiveCost(opToUnitIdx[orig.index]));
                else if (orig && orig.index < statCost.size())
                    w = double(std::max<uint32_t>(1u, statCost[orig.index]));
                opW[op.index] = w;
                double dIn = 0.0;
                const uint32_t isl = cut.operation[op.index];
                for (auto v : graph.opOperands(op)) {
                    const auto def = graph.valueDef(v);
                    if (def && def.index < curSize && cut.operation[def.index] == isl && topoRank[def.index] < idx)
                        dIn = std::max(dIn, opTop[def.index]);
                }
                opTop[op.index] = dIn + w;
            }
            for (std::size_t idx = postCutOps.size(); idx-- > 0;) {
                const auto op = postCutOps[idx];
                if (op.index >= curSize) continue;
                const uint32_t isl = cut.operation[op.index];
                double dOut = 0.0;
                for (auto res : graph.opResults(op)) {
                    for (const auto& use : graph.valueUsers(res)) {
                        const auto u = use.operation;
                        if (u && u.index < curSize && cut.operation[u.index] == isl && topoRank[u.index] > idx)
                            dOut = std::max(dOut, opBot[u.index]);
                    }
                }
                opBot[op.index] = opW[op.index] + dOut;
            }

            // Rank top-K critical multi-user pure producers per island.
            std::vector<std::vector<std::pair<double, OperationId>>> islCands(p);
            for (auto op : postCutOps) {
                if (!cheapPure(op)) continue;
                const auto res = graph.opResults(op).front();
                const auto uses = graph.valueUsers(res);
                if (uses.size() < 2 || uses.size() > 8) continue;
                const uint32_t isl = cut.operation[op.index];
                const double cpScore = opTop[op.index] + opBot[op.index] - opW[op.index];
                islCands[isl].emplace_back(cpScore, op);
            }

            std::size_t addedOps = 0, clonedCones = 0;
            std::vector<uint8_t> touched(curSize, 0u);
            for (uint32_t isl = 0; isl < p && addedOps < opBudget; ++isl) {
                auto& cands = islCands[isl];
                if (cands.empty()) continue;
                const std::size_t take = std::min(topKPerIsl * 2, cands.size());
                std::ranges::partial_sort(cands, cands.begin() + static_cast<std::ptrdiff_t>(take),
                                          [](const auto& a, const auto& b) {
                                              if (a.first != b.first) return a.first > b.first;
                                              return a.second.index < b.second.index;
                                          });
                std::size_t islCloned = 0;
                for (std::size_t ci = 0; ci < take && islCloned < topKPerIsl && addedOps < opBudget; ++ci) {
                    const auto prod = cands[ci].second;
                    if (touched[prod.index] || !cheapPure(prod)) continue;
                    const auto res = graph.opResults(prod).front();
                    // Collect distinct intra-island compute consumers (keep >=1 consumer on original).
                    std::vector<OperationId> consumers;
                    for (const auto& use : graph.valueUsers(res)) {
                        const auto u = use.operation;
                        if (!u || u.index >= curSize || sharedPhase[u.index] || cut.operation[u.index] != isl)
                            continue;
                        if (graph.opAttrRange(u).find(decodeFamilyAttr)) continue;
                        if (std::ranges::find(consumers, u) == consumers.end())
                            consumers.push_back(u);
                    }
                    if (consumers.size() < 2) continue;
                    // Sort consumers by highest downstream criticality (clone for up to 2 hottest non-first consumers).
                    std::ranges::sort(consumers, [&](OperationId a, OperationId b) {
                        if (opBot[a.index] != opBot[b.index]) return opBot[a.index] > opBot[b.index];
                        return a.index < b.index;
                    });
                    std::size_t clonedForProd = 0;
                    for (std::size_t ui = 0; ui + 1 < consumers.size() && clonedForProd < 2 && addedOps < opBudget; ++ui) {
                        const auto cons = consumers[ui];
                        if (touched[cons.index]) continue;
                        // Values already directly available to `cons`, plus max arrival time of `cons`'s other inputs.
                        std::unordered_set<ValueId, ValueIdHash> avail;
                        double maxOtherTop = 0.0;
                        for (auto a : graph.opOperands(cons)) {
                            if (a == res) continue;
                            avail.insert(a);
                            const auto adef = graph.valueDef(a);
                            if (adef && adef.index < curSize && cut.operation[adef.index] == isl)
                                maxOtherTop = std::max(maxOtherTop, opTop[adef.index]);
                        }
                        // Build minimal bounded pure backward cone from `prod` whose external leaves are
                        // constants, already in `avail`, or earlier island values finishing <= maxOtherTop
                        // (strictly zero new critical waits, 0 WAR edges!).
                        std::vector<OperationId> cone;
                        std::vector<std::pair<OperationId, std::size_t>> q;
                        q.emplace_back(prod, 0u);
                        bool feasible = true;
                        for (std::size_t qi = 0; qi < q.size() && feasible; ++qi) {
                            const auto [cur, depth] = q[qi];
                            if (std::ranges::find(cone, cur) != cone.end()) continue;
                            if (cone.size() >= maxConeOps || !cheapPure(cur) ||
                                cut.operation[cur.index] != isl || touched[cur.index]) {
                                feasible = false;
                                break;
                            }
                            cone.push_back(cur);
                            for (auto inp : graph.opOperands(cur)) {
                                if (avail.contains(inp)) continue;
                                const auto def = graph.valueDef(inp);
                                if (!def || graph.opKind(def) == gop::constant) continue;
                                // Stop cleanly at an existing non-late same-island producer (0 new critical waits!).
                                if (def.index < curSize && cut.operation[def.index] == isl &&
                                    opTop[def.index] <= maxOtherTop + 1e-6 &&
                                    opTop[def.index] + 1e-6 < opTop[prod.index]) {
                                    continue;
                                }
                                if (depth + 1 > maxConeDepth) {
                                    feasible = false;
                                    break;
                                }
                                q.emplace_back(def, depth + 1);
                            }
                        }
                        if (!feasible || cone.empty() || addedOps + cone.size() > opBudget) continue;
                        std::ranges::sort(cone, {}, [&](OperationId m) { return topoRank[m.index]; });
                        std::unordered_map<ValueId, ValueId, ValueIdHash> repl;
                        for (auto m : cone) {
                            const auto mClone = graph.createTemporaryOperation(graph.opKind(m));
                            for (auto a : graph.opOperands(m)) {
                                const auto it = repl.find(a);
                                graph.addOperand(mClone, it != repl.end() ? it->second : a);
                            }
                            const auto mOut = graph.opResults(m).front();
                            const auto mCopy = graph.createTemporaryValue(graph.valueLogicalType(mOut));
                            graph.addResult(mClone, mCopy);
                            const auto nAttr = graph.opAttrRange(m).size();
                            for (std::size_t j = 0; j < nAttr; ++j) {
                                const auto attr = graph.opAttrRange(m)[j];
                                graph.setAttrView(mClone, attr.key(), attr.value());
                            }
                            graph.copyOpSrcLoc(mClone, graph, m);
                            graph.copyValueSrcLoc(mCopy, graph, mOut);
                            if (mClone.index >= cut.operation.size()) cut.operation.resize(mClone.index + 1);
                            cut.operation[mClone.index] = isl;
                            if (staticModel) staticModel->inherit(canonOrigOp[m.index], mClone);
                            if (observer) observer->inherit(canonOrigOp[m.index], mClone);
                            if (inheritGuide && m.index < canonOrigOp.size() && canonOrigOp[m.index] && canonOrigRes[m.index])
                                clonedRecords.push_back({canonOrigOp[m.index], mClone, canonOrigRes[m.index], mCopy});
                            repl.emplace(mOut, mCopy);
                        }
                        const ValueId clonedRootVal = repl.at(res);
                        const std::size_t consArgs = graph.opOperands(cons).size();
                        for (std::size_t k = 0; k < consArgs; ++k) {
                            if (graph.opOperands(cons)[k] == res)
                                graph.replaceOperand(cons, k, clonedRootVal);
                        }
                        addedOps += cone.size();
                        ++clonedCones;
                        ++clonedForProd;
                        ++islCloned;
                        touched[cons.index] = 1u;
                    }
                    if (clonedForProd > 0) touched[prod.index] = 1u;
                }
            }
            cut.copies += addedOps;
            if (core::generationFlag("mtask-debug")) {
                std::fprintf(stderr, "[mtask-dbg-p8c2-clone] clonedCones=%zu addedOps=%zu budget=%zu\n",
                             clonedCones, addedOps, opBudget);
            }
        }
    }
    cut.staticPredef = std::move(staticModel);
    cut.staticObserver = std::move(observer);
    if (wantHier) schedule.copies.clear();
    if (inheritGuide && !clonedRecords.empty()) {
        std::size_t maxOpIdx = 0, maxValIdx = 0;
        for (const auto& r : clonedRecords) {
            maxOpIdx = std::max<std::size_t>(maxOpIdx, r.clone.index);
            maxValIdx = std::max<std::size_t>(maxValIdx, r.cloneResult.index);
        }
        guide::reserveClones(*model, clonedRecords.size(), clonedRecords.size(), maxOpIdx, maxValIdx);
        guide::inheritClonedRecordsBatch(*model, clonedRecords);
        guide::invalidateEventNeeds(*model);
    }
    if (wantHier && core::generationFlag("mtask-debug")) {
        std::fprintf(stderr,
                     "[mtask-dbg-hier-repcut] C=%u B=%u units=%zu clones=%zu opRep=%.3fx",
                     cut.islandCount, cut.lanesPerIsland, units.size(), cut.copies,
                     double(units.size() + cut.copies) / double(std::max<std::size_t>(1, units.size())));
        if (useLegacyGuideCosts && scenTbl.numScenarios > 0) {
            std::vector<double> scT(p * scenTbl.numScenarios, 0.0);
            std::vector<double> wlT(p * 4, 0.0);
            for (std::size_t ui = 0; ui < units.size(); ++ui) {
                for (uint64_t m = closure.members(units[ui].index); m; m &= m - 1)
                    scenTbl.updateIsland(ui, std::countr_zero(m), true, scT, wlT);
            }
            const auto m = scenTbl.evaluateIslands(p, scT, wlT);
            std::fprintf(stderr, " Emax=%.0f stragAmp=%.3fx wlMaxMean=[%.3f,%.3f,%.3f] ccdBlend=[",
                         m.expectedMakespan, m.stragglerAmplification,
                         m.workloadMaxOverMean[0], m.workloadMaxOverMean[1], m.workloadMaxOverMean[2]);
            for (unsigned c = 0; c < p; ++c)
                std::fprintf(stderr, "%s%.1fk", c ? "," : "", wlT[c * 4 + 3] * 1e-3);
            std::fprintf(stderr, "]");
        }
        std::fprintf(stderr, "\n");
    }
    annotateDecodeFamilies(graph, cut.operation);
    schedule.cones = classifyCones(graph, threads, false, {}, true);
    coarsenGraph(graph, schedule, threads);
}

static void recomputeSnEventsAfterHierNba(const Graph& graph, Schedule& schedule) {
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
            if (!events || events->selfEvent == emptyEvent) continue;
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
        if (firstEffect[node]) continue;
        auto& next = readers[node];
        for (const auto op : schedule.nodes[node].members) {
            const auto* events = analysis.find(op);
            if (!events || events->selfEvent != emptyEvent) continue;
            const bool outputLocal = isOutputPhaseRecomputable(schedule.cones, op);
            for (const auto value : graph.opResults(op)) {
                for (const auto& use : graph.valueUsers(value)) {
                    if (analysis.isComputeUse(use.operation, use.operandIndex)) {
                        const auto reader = owners[use.operation.index];
                        if (reader != noNode && reader != node) next.push_back(reader);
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
        if (pending[node] == 0) reverseOrder.push_back(node);
        for (const auto reader : readers[node]) producers[reader].push_back(node);
    }
    for (std::size_t i = 0; i < reverseOrder.size(); ++i) {
        for (const auto producer : producers[reverseOrder[i]])
            if (--pending[producer] == 0) reverseOrder.push_back(producer);
    }
    analysis.propagateEvents(reverseOrder, nodeEvents, readers);
    if (reverseOrder.size() != schedule.nodes.size()) {
        std::vector<NodeId> cyclic;
        for (NodeId node = 0; node < schedule.nodes.size(); ++node)
            if (pending[node]) cyclic.push_back(node);
        std::vector<EventId> previous;
        do {
            previous = nodeEvents;
            analysis.propagateEvents(cyclic, nodeEvents, readers);
        } while (nodeEvents != previous);
    }
    for (NodeId node = 0; node < schedule.nodes.size(); ++node)
        schedule.nodes[node].snEvent = analysis.event(nodeEvents[node]);
}

// Wave 13 P2-B (Astra §4.3–§4.4): Critical-path-targeted hierarchical selective deferred
// LocalNba selector operating on the ACTUAL coarsened intra-island MTask DAG (Pass 1 -> Peel -> Pass 2).
// Selects ONLY true single-write-operation (writeOpCount == 1, excluding merged regular+reset updates,
// latches, arrays, >64b states, and throwing ops) non-exported LocalInPlace states whose removal breaks
// complete PURE_RWAR critical-path MTask wait edges.
static std::size_t selectAndPeelHierLocalNbaFromMTasks(const Graph& graph,
                                                       Schedule& schedule,
                                                       const MTaskSchedule& plan,
                                                       std::span<const NodeId> plannedCompute) {
    const std::size_t globalBudget = w13LocalNbaBudget();
    const std::size_t islandCap = w13LocalNbaIslandCap();
    if (globalBudget == 0 || islandCap == 0) return 0;

    auto& cut = *schedule.stateCut;
    const uint32_t C = cut.islandCount;
    const std::size_t numNodes = schedule.nodes.size();
    const std::size_t numStates = schedule.states.size();
    if (C == 0 || numNodes == 0 || numStates == 0 || plan.tasks.empty()) return 0;

    const auto operations = graph.operations();
    const auto maxOpIndex = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<NodeId> opToNode(static_cast<std::size_t>(maxOpIndex) + 1, noNode);
    for (auto id : schedule.compute) {
        for (auto op : schedule.nodes[id].members)
            opToNode[op.index] = id;
    }

    // Map each compute supernode -> island-local MTask index [0 .. islTaskCount[c]).
    std::vector<uint32_t> nodeLocalTask(numNodes, UINT32_MAX);
    std::vector<uint32_t> islTaskCount(C, 0u);
    std::vector<std::vector<uint64_t>> islTaskW(C);
    std::vector<std::vector<uint32_t>> islTaskThread(C);
    for (uint32_t c = 0; c < C; ++c) {
        const uint32_t tb = cut.islandTaskBegin[c];
        const uint32_t te = cut.islandTaskEnd[c];
        islTaskCount[c] = te - tb;
        islTaskW[c].resize(islTaskCount[c], 1u);
        islTaskThread[c].resize(islTaskCount[c], 0u);
        for (uint32_t li = 0; li < islTaskCount[c]; ++li) {
            const auto& task = plan.tasks[tb + li];
            islTaskW[c][li] = std::max<uint64_t>(1u, task.cost);
            islTaskThread[c][li] = static_cast<uint32_t>(task.thread);
            for (std::size_t k = 0; k < task.slotCount; ++k) {
                const NodeId nid = plannedCompute[task.slotBegin + k];
                if (nid < numNodes) nodeLocalTask[nid] = li;
            }
        }
    }

    // Count exact write operations per state across ALL Compute boxes (Astra §4.4: exclude merged regular+reset!).
    std::unordered_map<OperationId, std::size_t, OperationIdHash> declToState;
    declToState.reserve(numStates);
    for (std::size_t s = 0; s < numStates; ++s)
        declToState.emplace(schedule.states[s].declaration, s);

    std::vector<std::vector<OperationId>> stateWriteOps(numStates);
    for (auto id : schedule.compute) {
        for (auto op : schedule.nodes[id].members) {
            if (!isWrite(graph.opKind(op))) continue;
            if (const auto it = declToState.find(stateDeclaration(graph, op)); it != declToState.end())
                stateWriteOps[it->second].push_back(op);
        }
    }

    // Strict P2-B single-write-op eligibility on non-exported LocalInPlace states.
    std::vector<uint8_t> eligible(numStates, 0u);
    std::size_t eligibleCount = 0;
    for (std::size_t s = 0; s < numStates; ++s) {
        const auto& row = schedule.states[s];
        const uint32_t ownerIsl = cut.owner[s];
        if (cut.exported[s] || !row.nba.empty() || row.writers.size() != 1) continue;
        if (cut.commitKind[s] != CommitKind::LocalInPlace) continue;
        if (stateWriteOps[s].size() != 1) continue; // Strict write-op count == 1 (excludes merged regular+reset!)
        if (!row.declaration || graph.opKind(row.declaration) != dialect::grh::op::registerDecl) continue;
        const auto lt = dialect::grh::stateLogicalType(graph, row.declaration);
        if (!lt.shape.empty() || lt.kind != core::ValueType::Logic ||
            lt.domain != core::LogicDomain::TwoState || lt.width <= 0 || lt.width > 64)
            continue;
        const OperationId wOp = stateWriteOps[s].front();
        const auto wKind = graph.opKind(wOp);
        if (wKind != dialect::grhsim::op::registerWritePort &&
            wKind != dialect::grhsim::op::registerWriteMaskPort)
            continue;
        if (!graph.opResults(wOp).empty()) continue;
        const NodeId wBoxId = row.writers.front();
        const uint32_t wTask = nodeLocalTask[wBoxId];
        if (wTask == UINT32_MAX) continue;
        const auto& wBox = schedule.nodes[wBoxId];
        if (wBox.decodeFamily || !wBox.decodeFamilies.empty()) continue;
        if (!wBox.snEvent || wBox.snEvent->kind == EventKind::Empty) continue;
        if (std::ranges::any_of(wBox.members, [&](OperationId m) { return graph.opKind(m) == simplify::fixedPoint; }))
            continue;
        bool hasCrossTaskLocalReader = false;
        for (auto r : row.readers) {
            if (r < numNodes && cut.islandOfNode[r] == ownerIsl &&
                nodeLocalTask[r] != UINT32_MAX && nodeLocalTask[r] != wTask) {
                hasCrossTaskLocalReader = true;
                break;
            }
        }
        if (!hasCrossTaskLocalReader) continue;
        bool operandsSafe = true;
        for (auto val : graph.opOperands(wOp)) {
            const auto def = graph.valueDef(val);
            if (!def) continue;
            if (def.index < opToNode.size() && opToNode[def.index] != noNode) {
                if (cut.islandOfNode[opToNode[def.index]] != ownerIsl) {
                    operandsSafe = false;
                    break;
                }
            }
        }
        if (!operandsSafe) continue;
        eligible[s] = 1u;
        ++eligibleCount;
    }

    auto packEdge = [](uint32_t u, uint32_t v) noexcept -> uint64_t {
        return (uint64_t{u} << 32) | uint64_t{v};
    };

    // Build exact per-island MTask edge-reason graph separating non-WAR (fixed) edges vs eligible WAR groups.
    std::vector<std::unordered_set<uint64_t>> fixedEdges(C);
    std::vector<std::unordered_map<uint64_t, std::vector<std::size_t>>> warEdgeStates(C);
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode || row.producer >= numNodes) continue;
        const uint32_t tu = nodeLocalTask[row.producer];
        if (tu == UINT32_MAX) continue;
        const uint32_t isl = cut.islandOfNode[row.producer];
        for (auto v : row.consumers) {
            if (v >= numNodes || cut.islandOfNode[v] != isl) continue;
            const uint32_t tv = nodeLocalTask[v];
            if (tv != UINT32_MAX && tu != tv) fixedEdges[isl].insert(packEdge(tu, tv));
        }
    }
    for (std::size_t s = 0; s < numStates; ++s) {
        const auto& st = schedule.states[s];
        const uint32_t isl = cut.owner[s];
        if (requiresComputeWar(graph, schedule, s)) {
            for (auto r : st.readers) {
                if (r >= numNodes || cut.islandOfNode[r] != isl) continue;
                const uint32_t tr = nodeLocalTask[r];
                if (tr == UINT32_MAX) continue;
                for (auto w : st.writers) {
                    if (w >= numNodes || cut.islandOfNode[w] != isl) continue;
                    const uint32_t tw = nodeLocalTask[w];
                    if (tw != UINT32_MAX && tr != tw) {
                        const uint64_t key = packEdge(tr, tw);
                        if (eligible[s]) warEdgeStates[isl][key].push_back(s);
                        else fixedEdges[isl].insert(key);
                    }
                }
            }
        }
        uint32_t prevTw = UINT32_MAX;
        for (auto w : st.writers) {
            if (w >= numNodes || cut.islandOfNode[w] != isl) continue;
            const uint32_t tw = nodeLocalTask[w];
            if (tw == UINT32_MAX) continue;
            if (prevTw != UINT32_MAX && prevTw != tw) fixedEdges[isl].insert(packEdge(prevTw, tw));
            prevTw = tw;
        }
    }
    {
        std::unordered_map<OperationId, NodeId, OperationIdHash> extOpNode;
        for (auto id : schedule.compute) {
            for (auto op : schedule.nodes[id].members)
                if (operationEffect(graph, op) == OpEffect::External)
                    extOpNode.emplace(op, id);
        }
        std::vector<uint32_t> prevExt(C, UINT32_MAX);
        for (auto op : orderedEffects(graph)) {
            const auto it = extOpNode.find(op);
            if (it == extOpNode.end() || relaxEffectOrder(graph, op, schedule.threadsDpi)) continue;
            const NodeId id = it->second;
            const uint32_t isl = cut.islandOfNode[id];
            const uint32_t tid = nodeLocalTask[id];
            if (isl < C && tid != UINT32_MAX) {
                if (prevExt[isl] != UINT32_MAX && prevExt[isl] != tid)
                    fixedEdges[isl].insert(packEdge(prevExt[isl], tid));
                prevExt[isl] = tid;
            }
        }
    }
    for (uint32_t c = 0; c < C; ++c) {
        for (auto& [k, vec] : warEdgeStates[c]) {
            std::ranges::sort(vec);
            vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
        }
    }

    std::vector<uint8_t> selected(numStates, 0u);
    std::vector<std::size_t> islSelected(C, 0u);
    std::size_t totalSelected = 0;

    constexpr uint64_t kCrossLaneHop = 120u;
    struct IslEval {
        uint64_t cp = 0;
        std::size_t zeroSlackEdges = 0;
        std::vector<uint64_t> dpFwd;
        std::vector<uint64_t> dpBwd;
        std::vector<uint64_t> activeWarKeys;
    };

    auto evalIslandMTaskCp = [&](uint32_t c, const std::vector<std::size_t>& extraSkip, bool collectKeys) -> IslEval {
        IslEval ev;
        const std::size_t n = islTaskCount[c];
        if (n == 0) return ev;
        std::vector<std::vector<uint32_t>> adj(n);
        std::vector<uint32_t> indeg(n, 0u);
        auto addE = [&](uint32_t u, uint32_t v) {
            adj[u].push_back(v);
            ++indeg[v];
        };
        for (uint64_t key : fixedEdges[c])
            addE(static_cast<uint32_t>(key >> 32), static_cast<uint32_t>(key & 0xffffffffu));
        for (const auto& [key, states] : warEdgeStates[c]) {
            if (fixedEdges[c].contains(key)) continue;
            bool active = false;
            for (std::size_t s : states) {
                if (selected[s]) continue;
                if (!extraSkip.empty() && std::ranges::find(extraSkip, s) != extraSkip.end()) continue;
                active = true;
                break;
            }
            if (active) {
                addE(static_cast<uint32_t>(key >> 32), static_cast<uint32_t>(key & 0xffffffffu));
                if (collectKeys) ev.activeWarKeys.push_back(key);
            }
        }
        std::vector<uint32_t> topo;
        topo.reserve(n);
        ev.dpFwd.assign(n, 0u);
        for (uint32_t i = 0; i < n; ++i) {
            ev.dpFwd[i] = islTaskW[c][i];
            if (indeg[i] == 0) topo.push_back(i);
        }
        for (std::size_t qi = 0; qi < topo.size(); ++qi) {
            const uint32_t u = topo[qi];
            for (uint32_t v : adj[u]) {
                const uint64_t hop = (islTaskThread[c][u] != islTaskThread[c][v]) ? kCrossLaneHop : 0u;
                const uint64_t cand = ev.dpFwd[u] + hop + islTaskW[c][v];
                if (cand > ev.dpFwd[v]) ev.dpFwd[v] = cand;
                if (--indeg[v] == 0) topo.push_back(v);
            }
        }
        for (uint32_t i = 0; i < n; ++i)
            ev.cp = std::max(ev.cp, ev.dpFwd[i]);
        ev.dpBwd.assign(n, 0u);
        for (std::size_t qi = topo.size(); qi-- > 0;) {
            const uint32_t u = topo[qi];
            uint64_t bestAfter = 0u;
            for (uint32_t v : adj[u]) {
                const uint64_t hop = (islTaskThread[c][u] != islTaskThread[c][v]) ? kCrossLaneHop : 0u;
                bestAfter = std::max(bestAfter, hop + ev.dpBwd[v]);
            }
            ev.dpBwd[u] = islTaskW[c][u] + bestAfter;
        }
        for (uint32_t u = 0; u < n; ++u) {
            for (uint32_t v : adj[u]) {
                const uint64_t hop = (islTaskThread[c][u] != islTaskThread[c][v]) ? kCrossLaneHop : 0u;
                if (ev.dpFwd[u] + hop + ev.dpBwd[v] == ev.cp) ++ev.zeroSlackEdges;
            }
        }
        return ev;
    };

    std::vector<IslEval> islEval(C);
    std::vector<uint64_t> islCpBefore(C, 0u);
    for (uint32_t c = 0; c < C; ++c) {
        islEval[c] = evalIslandMTaskCp(c, {}, true);
        islCpBefore[c] = islEval[c].cp;
    }

    // Iteratively break highest-gain complete PURE_RWAR MTask edge groups on hottest islands.
    std::vector<uint8_t> islExhausted(C, 0u);
    std::vector<uint32_t> islTieBreaks(C, 0u);
    while (totalSelected < globalBudget) {
        uint32_t targetIsl = UINT32_MAX;
        uint64_t bestIslCp = 0;
        for (uint32_t c = 0; c < C; ++c) {
            if (islExhausted[c] || islSelected[c] >= islandCap) continue;
            if (islEval[c].cp > bestIslCp) {
                bestIslCp = islEval[c].cp;
                targetIsl = c;
            }
        }
        if (targetIsl == UINT32_MAX) break;

        const std::size_t remBudget = std::min(globalBudget - totalSelected, islandCap - islSelected[targetIsl]);
        const auto& curEv = islEval[targetIsl];
        const uint64_t nearSlackTol = std::max<uint64_t>(50u, curEv.cp / 10u);

        int64_t bestGain = 0;
        std::vector<std::size_t> bestGroup;
        bool bestIsTieBreak = false;
        std::size_t bestTieZeroDrop = 0;

        for (uint64_t key : curEv.activeWarKeys) {
            const uint32_t u = static_cast<uint32_t>(key >> 32);
            const uint32_t v = static_cast<uint32_t>(key & 0xffffffffu);
            const uint64_t hop = (islTaskThread[targetIsl][u] != islTaskThread[targetIsl][v]) ? kCrossLaneHop : 0u;
            const uint64_t pathLen = curEv.dpFwd[u] + hop + curEv.dpBwd[v];
            if (pathLen + nearSlackTol < curEv.cp) continue;

            const auto it = warEdgeStates[targetIsl].find(key);
            if (it == warEdgeStates[targetIsl].end()) continue;
            std::vector<std::size_t> group;
            for (std::size_t s : it->second) {
                if (!selected[s]) group.push_back(s);
            }
            if (group.empty() || group.size() > remBudget) continue;

            const auto newEv = evalIslandMTaskCp(targetIsl, group, false);
            int64_t penalty = 0;
            for (std::size_t s : group)
                penalty += 24 + 2 * static_cast<int64_t>(schedule.states[s].readers.size());
            if (newEv.cp < curEv.cp) {
                const int64_t cpDrop = static_cast<int64_t>(curEv.cp - newEv.cp);
                const int64_t gain = cpDrop - penalty;
                if (gain > bestGain || (bestIsTieBreak && gain > 0)) {
                    bestGain = gain;
                    bestGroup = std::move(group);
                    bestIsTieBreak = false;
                }
            } else if (bestGroup.empty() && pathLen == curEv.cp &&
                       islTieBreaks[targetIsl] < 2u && group.size() <= 4u &&
                       newEv.zeroSlackEdges < curEv.zeroSlackEdges) {
                // Tied parallel critical path: unlock the 2nd critical branch cleanly!
                const std::size_t zDrop = curEv.zeroSlackEdges - newEv.zeroSlackEdges;
                if (zDrop > bestTieZeroDrop) {
                    bestTieZeroDrop = zDrop;
                    bestGroup = std::move(group);
                    bestIsTieBreak = true;
                }
            }
        }
        if (bestGroup.empty()) {
            islExhausted[targetIsl] = 1u;
            continue;
        }
        if (bestIsTieBreak) ++islTieBreaks[targetIsl];
        else islTieBreaks[targetIsl] = 0u;

        for (std::size_t s : bestGroup) {
            selected[s] = 1u;
            ++islSelected[targetIsl];
            ++totalSelected;
        }
        islEval[targetIsl] = evalIslandMTaskCp(targetIsl, {}, true);
    }

    if (totalSelected == 0) {
        std::fprintf(stderr, "[w13-local-nba] mode=quiescent eligible=%zu budget=%zu cap=%zu selected=0\n",
                     eligibleCount, globalBudget, islandCap);
        return 0;
    }

    // Peel selected single-write-op LocalInPlace states into st.nba (preserving all verify-events/plan invariants).
    std::vector<uint8_t> peeledOp(static_cast<std::size_t>(maxOpIndex) + 1, 0u);
    std::size_t totalNbaWriters = 0;
    for (std::size_t s = 0; s < numStates; ++s) {
        auto& st = schedule.states[s];
        if (selected[s]) {
            const OperationId wOp = stateWriteOps[s].front();
            peeledOp[wOp.index] = 1u;
            st.nba.push_back(wOp);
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
            const auto pos = unitPos[stateWriteOps[s].front().index];
            if (pos != UINT32_MAX) schedule.semanticOwners[pos] = pos;
        }
    }

    const auto capLimit = schedule.capacityLimit();
    for (auto& box : schedule.nodes) {
        std::erase_if(box.members, [&](OperationId op) { return peeledOp[op.index] != 0; });
        if (box.members.empty()) continue;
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
                if (pos != UINT32_MAX && schedule.semanticOwners[pos] == pos) ++roots;
            }
            box.oversizedSemanticRoots = roots > capLimit ? roots : 0;
        }
        setEventNodeLegacyFields(graph, box);
    }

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
        std::vector<NodeId> newCompute;
        newCompute.reserve(schedule.nodes.size());
        for (auto u : schedule.compute)
            if (remap[u] != noNode) newCompute.push_back(remap[u]);
        schedule.compute = std::move(newCompute);
        const auto remapList = [&](std::vector<NodeId>& list) {
            std::vector<NodeId> out;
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

    recomputeSnEventsAfterHierNba(graph, schedule);
    buildBoundaries(graph, schedule, 1);

    std::fprintf(stderr, "[w13-local-nba] mode=quiescent eligible=%zu budget=%zu cap=%zu selected=%zu perIsl=[",
                 eligibleCount, globalBudget, islandCap, totalSelected);
    for (uint32_t c = 0; c < C; ++c)
        std::fprintf(stderr, "%s%zu", c ? "," : "", islSelected[c]);
    std::fprintf(stderr, "] cpBefore=[");
    for (uint32_t c = 0; c < C; ++c)
        std::fprintf(stderr, "%s%llu", c ? "," : "", static_cast<unsigned long long>(islCpBefore[c]));
    std::fprintf(stderr, "] cpAfter=[");
    for (uint32_t c = 0; c < C; ++c)
        std::fprintf(stderr, "%s%llu", c ? "," : "", static_cast<unsigned long long>(islEval[c].cp));
    std::fprintf(stderr, "]\n");
    return totalSelected;
}

static void planHierarchicalStateWorkers(const Graph& graph, Schedule& schedule, const guide::Model* model,
                                         std::size_t threads) {
    const bool enableP2B =
        w13LocalNbaMode() == W13LocalNbaMode::Quiescent &&
        w13LocalNbaBudget() > 0 && w13LocalNbaIslandCap() > 0;
    for (int p2bPass = 0; p2bPass < 2; ++p2bPass) {
    auto& cut = *schedule.stateCut;
    const uint32_t C = cut.islandCount;
    const uint32_t B = cut.lanesPerIsland;
    const uint32_t totalLanes = C * B;
    const std::size_t numNodes = schedule.nodes.size();

    cut.islandOfNode.assign(numNodes, 0u);
    cut.lane.assign(numNodes, 0u);
    std::vector<std::vector<NodeId>> islandNodes(C);
    for (auto id : schedule.compute) {
        const auto& members = schedule.nodes[id].members;
        const uint32_t isl = cut.operation.at(members.front().index);
        if (isl >= C) throw std::logic_error("Invalid island id in hierarchical StateCut");
        for (auto op : members)
            if (cut.operation.at(op.index) != isl) throw std::logic_error("Mixed hierarchical state-cut box");
        cut.islandOfNode[id] = isl;
        cut.lane[id] = isl;
        islandNodes[isl].push_back(id);
    }

    // Strict structural verification: ZERO cross-island combinational boundaries!
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode) continue;
        const uint32_t pIsl = cut.islandOfNode.at(row.producer);
        for (auto user : row.consumers)
            if (cut.islandOfNode.at(user) != pIsl)
                throw std::logic_error("Cross-island combinational boundary in hierarchical StateCut");
    }

    // Classify all states: owner island, exported bit, exclusive CommitKind!
    const std::size_t numStates = schedule.states.size();
    cut.owner.assign(numStates, 0u);
    cut.exported.assign(numStates, false);
    cut.commitKind.assign(numStates, CommitKind::LocalInPlace);
    cut.commitOwner.assign(numStates, 0u);
    cut.traffic.assign(static_cast<std::size_t>(C) * C, 0u);
    cut.exports = 0;
    cut.remoteBits = 0;
    cut.crossGroupBits = 0;

    std::vector<uint8_t> isExportedState(numStates, 0u);
    std::vector<uint8_t> hasExportWriter(numNodes, 0u);
    std::vector<uint64_t> nodeExportCommitCost(numNodes, 0u);
    const bool hasModelCommit = model && model->sampleCount() > 0;
    // DSU uniting writer supernodes sharing any multi-writer exported state -> guaranteed single commitOwner lane!
    std::vector<uint32_t> dsuParent(numNodes);
    std::iota(dsuParent.begin(), dsuParent.end(), 0u);
    std::vector<uint8_t> inMultiExp(numNodes, 0u);
    auto dFind = [&](uint32_t x) {
        while (dsuParent[x] != x) x = dsuParent[x] = dsuParent[dsuParent[x]];
        return x;
    };
    auto dUnite = [&](uint32_t a, uint32_t b) {
        a = dFind(a); b = dFind(b);
        if (a != b) dsuParent[std::max(a, b)] = std::min(a, b);
    };

    for (std::size_t s = 0; s < numStates; ++s) {
        const auto& row = schedule.states[s];
        const uint32_t ownerIsl = cut.operation.at(row.declaration.index);
        if (ownerIsl >= C) throw std::logic_error("Invalid state owner island in hierarchical StateCut");
        cut.owner[s] = ownerIsl;
        for (auto id : row.writers)
            if (cut.islandOfNode.at(id) != ownerIsl)
                throw std::logic_error("Multiple islands own writers of one state");
        uint64_t remReaders = 0;
        if (!row.writers.empty() || !row.nba.empty()) {
            for (auto id : row.readers) {
                const uint32_t rIsl = cut.islandOfNode.at(id);
                if (rIsl != ownerIsl) remReaders |= (uint64_t{1} << rIsl);
            }
        }
        const bool isExp = (remReaders != 0);
        cut.exported[s] = isExp;
        isExportedState[s] = isExp ? 1u : 0u;
        const auto lt = dialect::grh::stateLogicalType(graph, row.declaration);
        if (isExp) {
            if (!row.nba.empty())
                throw std::logic_error("Exported state illegally assigned to local NBA");
            cut.commitKind[s] = lt.shape.empty() ? CommitKind::ExportScalar : CommitKind::ExportArray;
            ++cut.exports;
            for (auto id : row.writers) hasExportWriter[id] = 1u;
            if (!row.writers.empty() && cut.staticPredef) {
                const auto& costs = *cut.staticPredef;
                const auto price = priceStaticState(lt, costs.writerCount(row.declaration),
                                                    costs.stateToggleRate(row.declaration));
                nodeExportCommitCost[row.writers.front()] += price.p2Q / 256;
            } else if (!row.writers.empty()) {
                // P9C-2: Estimate Phase-2 p_commit work for this exported state and charge it
                // ONCE to row.writers.front() (multi-writer states share one multiExportComp!).
                const double tr = hasModelCommit ? model->stateToggleRatePerCycle(row.declaration) : 0.10;
                const uint64_t bytes = std::max<uint64_t>(1, (static_cast<uint64_t>(lt.width) + 7) / 8);
                uint64_t stateCommitW = 0;
                if (lt.shape.empty()) {
                    const double wS = 2.0 + tr * (12.0 + double(std::min<uint64_t>(bytes, 64)) * 0.5);
                    stateCommitW = std::max<uint64_t>(2, static_cast<uint64_t>(std::llround(wS)));
                } else {
                    const uint64_t effB = std::min<uint64_t>(bytes, 4096);
                    uint64_t numWriteOps = 0;
                    for (auto wid : row.writers) {
                        for (auto op : schedule.nodes[wid].members) {
                            if (isWrite(graph.opKind(op)) && stateDeclaration(graph, op) == row.declaration)
                                ++numWriteOps;
                        }
                    }
                    numWriteOps = std::max<uint64_t>(1, numWriteOps);
                    // Price BOTH wide memcmp arrays (effB) and multi-port dirty-flag scans (numWriteOps)!
                    const double wA = 24.0 + tr * (64.0 + double(effB) * 0.55 + double(numWriteOps) * 1.5) +
                                      double(numWriteOps) * 0.5;
                    stateCommitW = std::max<uint64_t>(24, static_cast<uint64_t>(std::llround(wA)));
                }
                nodeExportCommitCost[row.writers.front()] += stateCommitW;
            }
            if (row.writers.size() > 1) {
                const uint32_t firstW = static_cast<uint32_t>(row.writers.front());
                inMultiExp[firstW] = 1u;
                for (std::size_t wi = 1; wi < row.writers.size(); ++wi) {
                    const uint32_t nextW = static_cast<uint32_t>(row.writers[wi]);
                    inMultiExp[nextW] = 1u;
                    dUnite(firstW, nextW);
                }
            }
            for (uint64_t bits = remReaders; bits; bits &= bits - 1) {
                const uint32_t b = std::countr_zero(bits);
                cut.remoteBits += lt.width;
                if (cut.physicalCcdOfIsland(ownerIsl) != cut.physicalCcdOfIsland(b))
                    cut.crossGroupBits += lt.width;
                cut.traffic[static_cast<std::size_t>(ownerIsl) * C + b] += lt.width;
                cut.traffic[static_cast<std::size_t>(b) * C + ownerIsl] += lt.width;
            }
        } else {
            cut.commitKind[s] = !row.nba.empty() ? CommitKind::LocalNba : CommitKind::LocalInPlace;
        }
    }

    std::vector<uint32_t> multiExportComp(numNodes, UINT32_MAX);
    for (std::size_t u = 0; u < numNodes; ++u)
        if (inMultiExp[u]) multiExportComp[u] = dFind(static_cast<uint32_t>(u));

    // P8C-1b: Build island-local CSR slices ONCE in O(E + S + N_op) instead of O(I * (E + S + N_op)).
    std::vector<uint32_t> nodeLocalIdx(numNodes, UINT32_MAX);
    std::vector<IslandGraphSlice> slices(C);
    for (uint32_t c = 0; c < C; ++c) {
        slices[c].nodes = islandNodes[c];
        for (std::size_t li = 0; li < islandNodes[c].size(); ++li)
            nodeLocalIdx[islandNodes[c][li]] = static_cast<uint32_t>(li);
    }
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode || row.producer >= numNodes) continue;
        const uint32_t lu = nodeLocalIdx[row.producer];
        if (lu == UINT32_MAX) continue;
        const uint32_t isl = cut.islandOfNode[row.producer];
        for (auto v : row.consumers) {
            if (v >= numNodes) continue;
            const uint32_t lv = nodeLocalIdx[v];
            if (lv == UINT32_MAX || cut.islandOfNode[v] != isl)
                throw std::logic_error("Cross-island combinational boundary detected in planHierarchicalStateWorkers");
            if (lu != lv) slices[isl].edges.emplace_back(lu, lv);
        }
    }
    for (std::size_t s = 0; s < numStates; ++s) {
        const auto& st = schedule.states[s];
        const uint32_t ownerIsl = cut.owner[s];
        // Wave 13 P2-A (Astra §4.1): Filter redundant Phase-1 reader->writer WAR edges ONLY
        // for proven deferred exported states (`!requiresComputeWar`), keeping WAW intact.
        if (requiresComputeWar(graph, schedule, s)) {
            for (auto r : st.readers) {
                if (r >= numNodes || nodeLocalIdx[r] == UINT32_MAX || cut.islandOfNode[r] != ownerIsl) continue;
                const uint32_t lr = nodeLocalIdx[r];
                for (auto w : st.writers) {
                    if (w < numNodes && nodeLocalIdx[w] != UINT32_MAX && cut.islandOfNode[w] == ownerIsl && lr != nodeLocalIdx[w])
                        slices[ownerIsl].edges.emplace_back(lr, nodeLocalIdx[w]);
                }
            }
        }
        uint32_t prevW = UINT32_MAX;
        for (auto w : st.writers) {
            if (w >= numNodes || nodeLocalIdx[w] == UINT32_MAX || cut.islandOfNode[w] != ownerIsl) continue;
            const uint32_t lw = nodeLocalIdx[w];
            if (prevW != UINT32_MAX && prevW != lw)
                slices[ownerIsl].edges.emplace_back(prevW, lw);
            prevW = lw;
        }
    }
    std::unordered_map<core::OperationId, NodeId, core::OperationIdHash> extOpNode;
    for (auto id : schedule.compute) {
        for (auto op : schedule.nodes[id].members)
            if (core::operationEffect(graph, op) == core::OpEffect::External)
                extOpNode.emplace(op, id);
    }
    std::vector<uint32_t> prevExtByIsl(C, UINT32_MAX);
    for (auto op : orderedEffects(graph)) {
        const auto it = extOpNode.find(op);
        if (it == extOpNode.end() || relaxEffectOrder(graph, op, schedule.threadsDpi)) continue;
        const NodeId id = it->second;
        const uint32_t isl = cut.islandOfNode[id];
        const uint32_t lid = nodeLocalIdx[id];
        if (prevExtByIsl[isl] != UINT32_MAX && prevExtByIsl[isl] != lid)
            slices[isl].edges.emplace_back(prevExtByIsl[isl], lid);
        prevExtByIsl[isl] = lid;
    }

    // Plan C completely independent 1xB intra-island MTask DAGs!
    auto& plan = schedule.mtasks.emplace();
    plan.simThreads = schedule.simThreads;
    plan.placementMode = PlacementMode::HierarchicalKm1;
    plan.freezeSchedule = false;
    cut.islandTaskBegin.assign(C, 0u);
    cut.islandTaskEnd.assign(C, 0u);

    std::vector<NodeId> newCompute;
    newCompute.reserve(schedule.compute.size());
    // Island planning reads the shared graph and only writes local results.
    // Limit concurrent solvers (each KM1 solve also has internal workers).
    // Keep the original direct append path for non-static guides.
    struct IslandPlan {
        std::vector<MTask> tasks;
        std::vector<NodeId> order;
        std::string diagnostics;
        uint64_t cp = 0;
        std::size_t edges = 0;
    };
    const bool parallel = cut.staticPredef && threads > 1 && C > 1;
    std::vector<IslandPlan> parts(C);
    auto solveIsland = [&](uint32_t c) {
        auto& local = parts[c];
        planMTasksIsland(graph, schedule, islandNodes[c], c, cut.physicalCcdOfIsland(c), B, multiExportComp,
                         hasExportWriter, isExportedState, model, parallel ? local.tasks : plan.tasks,
                         parallel ? local.order : newCompute, &slices[c], &local.cp, &local.edges,
                         nodeExportCommitCost, parallel ? &local.diagnostics : nullptr);
    };
    if (parallel) simplify::parallelFor(C, std::min<std::size_t>(8, threads), solveIsland);
    for (uint32_t c = 0; c < C; ++c) {
        cut.islandTaskBegin[c] = static_cast<uint32_t>(plan.tasks.size());
        auto& local = parts[c];
        if (parallel) {
            // Waits use lane-local steps. Only task and slot indices need
            // rebasing when appending in deterministic island order.
            if (!local.diagnostics.empty()) std::fputs(local.diagnostics.c_str(), stderr);
            for (auto& task : local.tasks) {
                task.id += cut.islandTaskBegin[c];
                task.slotBegin += newCompute.size();
                plan.tasks.push_back(std::move(task));
            }
            newCompute.insert(newCompute.end(), local.order.begin(), local.order.end());
        } else {
            solveIsland(c);
        }
        plan.criticalPathCost = std::max(plan.criticalPathCost, local.cp);
        plan.dagEdges += local.edges;
        cut.islandTaskEnd[c] = static_cast<uint32_t>(plan.tasks.size());
    }
    if (p2bPass == 0 && enableP2B) {
        if (selectAndPeelHierLocalNbaFromMTasks(graph, schedule, plan, newCompute) > 0)
            continue;
    }
    schedule.compute.swap(newCompute);

    // Map each compute supernode -> assigned global lane & verify ZERO cross-island waits!
    std::vector<uint32_t> nodeThread(numNodes, UINT32_MAX);
    std::vector<uint64_t> threadWork(totalLanes, 0);
    for (uint32_t c = 0; c < C; ++c) {
        const uint32_t expectedPccd = cut.physicalCcdOfIsland(c);
        for (uint32_t tid = cut.islandTaskBegin[c]; tid < cut.islandTaskEnd[c]; ++tid) {
            const auto& task = plan.tasks[tid];
            if (task.homeIsland != c || task.homeCcd != expectedPccd ||
                task.thread < c * B || task.thread >= (c + 1) * B)
                throw std::logic_error("Task thread/geometry out of owning island range in hierarchical StateCut");
            for (const auto& w : task.waits) {
                if (w.thread < c * B || w.thread >= (c + 1) * B)
                    throw std::logic_error("Cross-island MTask wait detected in hierarchical StateCut");
            }
            plan.totalCost += task.cost;
            plan.crossThreadWaits += task.waits.size();
            threadWork[task.thread] += task.cost;
            for (std::size_t s = 0; s < task.slotCount; ++s)
                nodeThread[schedule.compute[task.slotBegin + s]] = task.thread;
        }
    }
    plan.maxThreadCost = threadWork.empty() ? 0 : *std::ranges::max_element(threadWork);

    // Map each compute operation -> assigned global lane so hierarchical LocalNba states
    // inherit an authoritative owner lane inside [ownerIsl*B, (ownerIsl+1)*B).
    const auto allOps = graph.operations();
    const auto maxOpIdxForCommit = allOps.empty() ? 0u :
        std::ranges::max(allOps, {}, &OperationId::index).index;
    std::vector<uint32_t> opThreadForCommit(static_cast<std::size_t>(maxOpIdxForCommit) + 1, UINT32_MAX);
    for (NodeId id = 0; id < numNodes; ++id) {
        if (nodeThread[id] == UINT32_MAX) continue;
        for (auto op : schedule.nodes[id].members)
            if (op.index < opThreadForCommit.size()) opThreadForCommit[op.index] = nodeThread[id];
    }

    // Assign immutable commitOwner[s] in [owner*B, (owner+1)*B) & strictly verify single-lane ownership!
    cut.exportHotBucket.assign(numStates, 4u);
    const bool hasModel = model && model->sampleCount() > 0;
    for (std::size_t s = 0; s < numStates; ++s) {
        const auto& row = schedule.states[s];
        const uint32_t baseLane = cut.owner[s] * B;
        if (cut.exported[s] && !row.writers.empty()) {
            uint32_t lane0 = UINT32_MAX;
            for (auto w : row.writers) {
                const uint32_t t = nodeThread[w];
                if (t == UINT32_MAX || t < baseLane || t >= baseLane + B)
                    throw std::logic_error("Exported state writer missing valid island lane");
                if (lane0 == UINT32_MAX) lane0 = t;
                else if (lane0 != t)
                    throw std::logic_error("Exported state has writers on multiple lanes (violates private commitOwner!)");
            }
            cut.commitOwner[s] = lane0;
        } else if (!cut.exported[s] && !row.nba.empty()) {
            uint32_t lane = baseLane;
            for (auto wOp : row.nba) {
                for (auto val : graph.opOperands(wOp)) {
                    const auto def = graph.valueDef(val);
                    if (def && def.index < opThreadForCommit.size()) {
                        const uint32_t t = opThreadForCommit[def.index];
                        if (t != UINT32_MAX && t >= baseLane && t < baseLane + B) {
                            lane = t;
                            break;
                        }
                    }
                }
                if (lane != baseLane) break;
            }
            cut.commitOwner[s] = lane;
        } else {
            cut.commitOwner[s] = baseLane;
        }
        if (cut.exported[s]) {
            if (cut.staticPredef || hasModel) {
                const double tr = cut.staticPredef ? cut.staticPredef->stateToggleRate(row.declaration)
                                                   : model->stateToggleRatePerCycle(row.declaration);
                if (tr >= 0.10) cut.exportHotBucket[s] = 0u;
                else if (tr >= 0.01) cut.exportHotBucket[s] = 1u;
                else if (tr >= 0.001) cut.exportHotBucket[s] = 2u;
                else if (tr > 1e-6) cut.exportHotBucket[s] = 3u;
                else cut.exportHotBucket[s] = 4u;
            } else {
                cut.exportHotBucket[s] = 0u;
            }
        }
    }

    if (core::generationFlag("mtask-debug")) {
        std::size_t fixedCnt = 0;
        for (const auto& t : plan.tasks) fixedCnt += t.fixedWorker ? 1 : 0;
        std::fprintf(stderr,
                     "[mtask-dbg-hier-plan] I=%u B=%u P=%u L=%u tasks=%zu fixed=%zu(%.1f%%) exports=%zu remoteBits=%zu xCcdBits=%zu dagEdges=%zu maxCP=%llu waits=%zu (0 xIsl!) perIsl=[",
                     C, B, cut.physicalCcdCount(), cut.lanesPerPhysicalCcd(), plan.tasks.size(), fixedCnt,
                     plan.tasks.empty() ? 0.0 : (100.0 * double(fixedCnt) / double(plan.tasks.size())),
                     cut.exports, cut.remoteBits, cut.crossGroupBits, plan.dagEdges,
                     static_cast<unsigned long long>(plan.criticalPathCost), plan.crossThreadWaits);
        for (uint32_t c = 0; c < C; ++c)
            std::fprintf(stderr, "%s%u", c ? "," : "", cut.islandTaskEnd[c] - cut.islandTaskBegin[c]);
        std::fprintf(stderr, "]\n");
    }
    break;
    } // end p2bPass loop
}

void planStateWorkers(const Graph& graph, Schedule& schedule, const guide::Model* model, std::size_t threads) {
    auto& cut = *schedule.stateCut;
    if (cut.hierarchical) {
        planHierarchicalStateWorkers(graph, schedule, model, threads);
        return;
    }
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
