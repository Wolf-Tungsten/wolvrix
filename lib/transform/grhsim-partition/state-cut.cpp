#include "state-cut.hpp"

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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <ranges>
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
        std::size_t numTrackedStates = 0;
        bool cpAware = true;
    };

    void refineScenarios(Indices& part, const HyperGraph& h,
                         const guide::RepCutScenarioTable& scenTbl,
                         const Indices& opToUnitIdx, const Indices& statCost,
                         const RefineContext& ctx) {
        const auto p = load.size();
        const auto K = scenTbl.numScenarios;
        const auto nWl = std::min<std::size_t>(3, std::max<std::size_t>(1, scenTbl.numWorkloads));
        if (p <= 1 || K == 0) {
            refine(part, h);
            return;
        }
        const double invB = 1.0 / double(std::max<uint32_t>(1u, ctx.lanesPerIsland));
        const bool useCpAware = ctx.cpAware && ctx.rootCpVal.size() == part.size();
        const bool trackExports = ctx.cpAware && ctx.numTrackedStates > 0 &&
                                  ctx.opReadState.size() == members_.size() &&
                                  ctx.rootOwnedStates.size() == part.size();

        std::vector<double> scT(p * K, 0.0);
        std::vector<double> wlT(p * 4, 0.0);
        std::vector<uint64_t> statLoad(p, 0);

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
        std::vector<uint8_t> rootCpBin(part.size(), 0u);
        std::vector<uint32_t> cpHist(p * 64, 0u);
        std::vector<uint64_t> cpMask(p, 0ull);
        std::vector<double> fixedMass(p, 0.0);
        std::vector<double> fixedSqMass(p, 0.0);
        if (useCpAware) {
            for (std::size_t v = 0; v < part.size(); ++v) {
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

        // Exact incremental state export tracking.
        std::vector<uint32_t> readerRefs;
        std::vector<uint64_t> readerMask;
        std::vector<uint32_t> stateOwner;
        int64_t totalExportedStates = 0;
        if (trackExports) {
            readerRefs.assign(ctx.numTrackedStates * p, 0u);
            readerMask.assign(ctx.numTrackedStates, 0ull);
            stateOwner.assign(ctx.numTrackedStates, 0u);
            for (std::size_t v = 0; v < part.size(); ++v)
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
                statLoad[c] += sc;
                if (ui != none) scenTbl.updateIsland(ui, c, true, scT, wlT);
                if (rsid != none) {
                    if (readerRefs[static_cast<std::size_t>(rsid) * p + c]++ == 0)
                        readerMask[rsid] |= (uint64_t{1} << c);
                }
            }
        }
        if (trackExports) {
            for (std::size_t s = 0; s < ctx.numTrackedStates; ++s)
                if ((readerMask[s] & ~(uint64_t{1} << stateOwner[s])) != 0ull)
                    ++totalExportedStates;
        }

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
                    const bool wasExp = (readerMask[sid] & ~(uint64_t{1} << stateOwner[sid])) != 0ull;
                    stateOwner[sid] = c;
                    const bool nowExp = (readerMask[sid] & ~(uint64_t{1} << c)) != 0ull;
                    totalExportedStates += int64_t(nowExp) - int64_t(wasExp);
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
                    load[c] += cost_[op];
                    statLoad[c] += sc;
                } else {
                    load[c] -= cost_[op];
                    statLoad[c] -= sc;
                }
                if (ui != none) scenTbl.updateIsland(ui, c, add, scT, wlT);
                if (trackExports && ctx.opReadState[op] != none) {
                    const uint32_t sid = ctx.opReadState[op];
                    const bool wasExp = (readerMask[sid] & ~(uint64_t{1} << stateOwner[sid])) != 0ull;
                    auto& rref = readerRefs[static_cast<std::size_t>(sid) * p + c];
                    if (add) {
                        if (rref++ == 0) readerMask[sid] |= (uint64_t{1} << c);
                    } else {
                        if (--rref == 0) readerMask[sid] &= ~(uint64_t{1} << c);
                    }
                    const bool nowExp = (readerMask[sid] & ~(uint64_t{1} << stateOwner[sid])) != 0ull;
                    totalExportedStates += int64_t(nowExp) - int64_t(wasExp);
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
            // Penalize fixed-worker execution mass concentration (sqrt(sum f^2) proxy for worst lane).
            return 0.06 * std::sqrt(std::max(0.0, fsq));
        };

        Indices order(part.size());
        std::iota(order.begin(), order.end(), 0);
        std::ranges::stable_sort(order, std::greater{}, [&](auto v) { return h.nodeWeights[v]; });
        const auto inc = incident(h);
        Indices pins(h.edges.size() * p);
        for (auto v : order)
            for (auto e : inc[v]) ++pins[e * p + part[v]];

        Indices seen(cost_.size());
        uint32_t stamp = 0;
        std::vector<Indices> deltaOps(p);
        std::vector<Indices> deltaRawOps(p);
        std::vector<uint64_t> deltaStat(p);
        std::vector<double> deltaLive(p);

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

            refreshTop3();

            // Identify top scenario straggler islands.
            std::vector<uint32_t> stragHits(p, 0);
            for (std::size_t k = 0; k < K; ++k)
                ++stragHits[top3[k][0]];

            std::size_t moved = 0;
            for (auto v : order) {
                const auto src = part[v];
                bool overloaded = wlT[src * 4 + 3] > avgBlend * 1.015 || stragHits[src] * p > K * 11 / 10;
                if (!overloaded) {
                    for (std::size_t w = 0; w < nWl; ++w)
                        if (wlT[src * 4 + w] > avgWl[w] * 1.04) { overloaded = true; break; }
                }
                if (!overloaded) continue;

                const double srcCpBefore = cpProxyOf(src);
                const double basePen = fixedPenalty(src, 0.0) +
                                       (trackExports ? double(totalExportedStates) * meanExportCost : 0.0);
                const double baseObj = evalPairFast(src, none, srcCpBefore, 0.0, basePen);
                const double beforeSrcBlend = wlT[src * 4 + 3];
                const double avgStat = double(std::accumulate(statLoad.begin(), statLoad.end(), uint64_t{})) / double(p);
                const uint64_t statCap = static_cast<uint64_t>(avgStat * (pass < 3 ? 1.35 : 1.48));
                const double vFm = (useCpAware && v < ctx.rootWriterMass.size()) ? ctx.rootWriterMass[v] : 0.0;
                const double vCp = useCpAware ? ctx.rootCpVal[v] : 0.0;

                updateScen(v, src, false);
                const double srcCpAfter = cpProxyOf(src);
                const double removedLive = beforeSrcBlend - wlT[src * 4 + 3];
                uint32_t best = src;
                double bestObj = baseObj;

                if (removedLive > 1e-6) {
                    // Pick top-3 lightest islands by blended live load + incident hyperedge neighbors.
                    std::array<uint32_t, 3> light{none, none, none};
                    for (uint32_t dst = 0; dst < p; ++dst) {
                        if (dst == src || wlT[dst * 4 + 3] >= avgBlend * 1.04) continue;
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
                    for (uint32_t dst = 0; dst < p; ++dst) {
                        if (dst == src || wlT[dst * 4 + 3] >= avgBlend * 1.02) continue;
                        if (std::ranges::any_of(inc[v], [&](auto e) { return pins[e * p + dst]; }))
                            candidates |= uint64_t{1} << dst;
                    }

                    if (candidates) {
                        if (!++stamp) {
                            std::ranges::fill(seen, 0);
                            ++stamp;
                        }
                        for (uint64_t bits = candidates; bits; bits &= bits - 1) {
                            const auto dst = std::countr_zero(bits);
                            deltaOps[dst].clear();
                            deltaRawOps[dst].clear();
                            deltaStat[dst] = 0;
                            deltaLive[dst] = 0.0;
                        }
                        uint64_t activeCand = candidates;
                        work_ = roots_[v];
                        while (activeCand && !work_.empty()) {
                            const auto op = work_.back();
                            work_.pop_back();
                            auto missing = activeCand & ~members_[op];
                            if (!missing || seen[op] == stamp) continue;
                            seen[op] = stamp;
                            const uint64_t sc = op < statCost.size() ? statCost[op] : 1u;
                            const uint32_t ui = op < opToUnitIdx.size() ? opToUnitIdx[op] : none;
                            const double lv = ui != none ? scenTbl.estimatedLiveCost(ui) : 0.0;
                            for (; missing; missing &= missing - 1) {
                                const auto dst = std::countr_zero(missing);
                                deltaStat[dst] += sc;
                                deltaLive[dst] += lv;
                                if (statLoad[dst] + deltaStat[dst] > statCap) {
                                    activeCand &= ~(uint64_t{1} << dst);
                                    continue;
                                }
                                if (ui != none) deltaOps[dst].push_back(ui);
                                if (trackExports && ctx.opReadState[op] != none) deltaRawOps[dst].push_back(op);
                            }
                            work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
                        }
                        const double repLimit = removedLive * (pass < 2 ? 1.25 : (pass < 4 ? 1.45 : 1.75));
                        for (uint64_t bits = activeCand; bits; bits &= bits - 1) {
                            const auto dst = std::countr_zero(bits);
                            if (deltaLive[dst] > repLimit) continue;
                            for (auto ui : deltaOps[dst]) scenTbl.updateIsland(ui, dst, true, scT, wlT);
                            // Estimate export count delta for moving root v to dst.
                            int64_t candExp = totalExportedStates;
                            if (trackExports) {
                                for (uint32_t op : deltaRawOps[dst]) {
                                    const uint32_t sid = ctx.opReadState[op];
                                    const uint64_t m0 = readerMask[sid];
                                    if ((m0 & (uint64_t{1} << dst)) == 0ull) {
                                        const bool wasE = (m0 & ~(uint64_t{1} << stateOwner[sid])) != 0ull;
                                        const bool nowE = ((m0 | (uint64_t{1} << dst)) & ~(uint64_t{1} << stateOwner[sid])) != 0ull;
                                        candExp += int64_t(nowE) - int64_t(wasE);
                                    }
                                }
                                for (uint32_t sid : ctx.rootOwnedStates[v]) {
                                    if (sid >= ctx.numTrackedStates) continue;
                                    const uint64_t m0 = readerMask[sid];
                                    const bool wasE = (m0 & ~(uint64_t{1} << stateOwner[sid])) != 0ull;
                                    const bool nowE = (m0 & ~(uint64_t{1} << dst)) != 0ull;
                                    candExp += int64_t(nowE) - int64_t(wasE);
                                }
                            }
                            const double dstCpAfter = std::max(cpProxyOf(dst), vCp);
                            const double candPen = fixedPenalty(src, 0.0) + fixedPenalty(dst, vFm) -
                                                   fixedPenalty(dst, 0.0) +
                                                   (trackExports ? double(candExp) * meanExportCost : 0.0);
                            const double extraLive = std::max(0.0, deltaLive[dst] - removedLive);
                            const double candObj = evalPairFast(src, dst, srcCpAfter, dstCpAfter,
                                                                candPen + 0.04 * extraLive);
                            for (auto ui : deltaOps[dst]) scenTbl.updateIsland(ui, dst, false, scT, wlT);
                            if (candObj + 1e-6 < bestObj) {
                                bestObj = candObj;
                                best = dst;
                            }
                        }
                    }
                }
                if (best != src) {
                    for (auto e : inc[v]) {
                        --pins[e * p + src];
                        ++pins[e * p + best];
                    }
                    part[v] = best;
                    ++moved;
                }
                updateScen(v, part[v], true);
                if (best != src) {
                    // Refresh top3 incrementally for src & best.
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
                }
            }
            if (moved == 0) break;
        }
    }

    struct WarmStartContext {
        uint32_t lanesPerIsland = 8;
        std::size_t baseUnitCount = 1;
        std::array<double, 3> wlWeights{0.45, 0.35, 0.20};
        std::size_t numWorkloads = 3;
        std::vector<std::array<double, 3>> islP1;      // [p][3] measured p1_max per island
        std::vector<std::array<double, 3>> islSum;     // [p][3] measured 8-core task_sum per island
        std::vector<std::array<double, 3>> vertexTick; // [numVerts][3] attributed silicon ticks per vertex
        std::vector<std::string> vertexSymbol;         // [numVerts] primary RTL hierarchy symbol for module clustering
        std::span<const uint8_t> pinnedVertex;         // [numVerts] 1 = locked (giant arrays)
        std::span<const uint32_t> opReadState;         // [size] tracked state id or none
        std::span<const std::vector<uint32_t>> rootOwnedStates;
        std::span<const uint64_t> stateBitWidth;       // [numTrackedStates]
        std::span<const double> stateP2Weight;         // [numTrackedStates] Phase-2 commit cost (array ports + memcmp + toggle)
        std::span<const double> stateP3Weight;         // [numTrackedStates] Phase-3 per-remote-reader pull/shadow cost
        std::span<const uint8_t> stateNoNewExport;     // [numTrackedStates] 1 = forbid newly exporting (>=128p or >=512B array)
        std::size_t numTrackedStates = 0;
        // Wave 11 (P11C-2): Optional K-window stochastic multi-scenario matrix (#GrhWarmStartScenarios01).
        std::size_t numScenarios = 0;
        std::vector<double> scenProb;                  // [K] normalized probabilities summing to 1.0
        std::vector<uint8_t> scenWl;                   // [K] workload index in {0, 1, 2}
        std::vector<double> scenIslP1;                 // [p * K] observed p1_max(c, k)
        std::vector<double> scenIslSum;                // [p * K] observed task_sum(c, k)
        std::vector<float> vertScenTick;               // [numVerts * K] attributed ticks(v, k)
        double maxOpRepGrowth = 0.015;
        double maxExportGrowth = 0.025;
        double maxRemoteBitsGrowth = 0.20;
        double targetRatio = 1.06;
        std::size_t maxMovedVertices = 8000;
        bool allowExportColoc = true;
    };

    void refineWarmStart(Indices& part, const HyperGraph& h,
                         const guide::RepCutScenarioTable* scenTbl,
                         const Indices& opToUnitIdx, const Indices& statCost,
                         const WarmStartContext& ctx) {
        const std::size_t p = load.size();
        const std::size_t nVerts = part.size();
        if (p <= 1 || nVerts == 0) return;
        const std::size_t nWl = std::clamp<std::size_t>(ctx.numWorkloads, 1, 3);
        const bool hasScen = scenTbl && scenTbl->numScenarios > 0 && !opToUnitIdx.empty();
        const bool trackExports = ctx.numTrackedStates > 0 &&
                                  ctx.opReadState.size() == members_.size() &&
                                  ctx.rootOwnedStates.size() == nVerts &&
                                  ctx.stateBitWidth.size() == ctx.numTrackedStates;

        auto opLiveOf = [&](uint32_t op) -> double {
            if (hasScen && op < opToUnitIdx.size() && opToUnitIdx[op] != none)
                return scenTbl->estimatedLiveCost(opToUnitIdx[op]);
            return op < cost_.size() ? double(cost_[op]) : 1.0;
        };

        std::vector<uint64_t> statLoad(p, 0);
        std::vector<double> initGuideLive(p, 0.0);
        std::vector<uint32_t> readerRefs;
        std::vector<uint64_t> readerMask;
        std::vector<uint32_t> stateOwner;
        uint64_t totalActiveOps = 0;
        int64_t totalExportedStates = 0;
        int64_t totalRemoteBits = 0;
        double totalP2Score = 0.0;
        double totalP3Score = 0.0;
        const bool hasP23Weights = trackExports &&
                                   ctx.stateP2Weight.size() == ctx.numTrackedStates &&
                                   ctx.stateP3Weight.size() == ctx.numTrackedStates;
        const bool hasNoNewExp = trackExports && ctx.stateNoNewExport.size() == ctx.numTrackedStates;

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
            for (uint64_t bits = m; bits; bits &= bits - 1) {
                const auto c = static_cast<uint32_t>(std::countr_zero(bits));
                ++totalActiveOps;
                statLoad[c] += sc;
                initGuideLive[c] += opLiveOf(op);
                if (rsid != none) {
                    if (readerRefs[static_cast<std::size_t>(rsid) * p + c]++ == 0)
                        readerMask[rsid] |= (uint64_t{1} << c);
                }
            }
        }
        if (trackExports) {
            for (std::size_t s = 0; s < ctx.numTrackedStates; ++s) {
                const uint64_t rem = readerMask[s] & ~(uint64_t{1} << stateOwner[s]);
                if (rem != 0ull) {
                    ++totalExportedStates;
                    const auto nRem = static_cast<int64_t>(std::popcount(rem));
                    totalRemoteBits += nRem * static_cast<int64_t>(ctx.stateBitWidth[s]);
                    if (hasP23Weights) {
                        totalP2Score += ctx.stateP2Weight[s];
                        totalP3Score += double(nRem) * ctx.stateP3Weight[s];
                    }
                }
            }
        }

        const uint64_t initActiveOps = totalActiveOps;
        const int64_t initExports = totalExportedStates;
        const int64_t initRemoteBits = totalRemoteBits;
        const double initP2Score = totalP2Score;
        const double initP3Score = totalP3Score;
        // Calibrate marginal p2/p3 tick prices to m9-base silicon (p2~1200 t/c, p3~4500 t/c).
        const double p2TickPerUnit = (hasP23Weights && initP2Score > 1.0) ? (1400.0 / initP2Score) : 0.0;
        const double p3TickPerUnit = (hasP23Weights && initP3Score > 1.0) ? (4500.0 / initP3Score) : 0.0;
        const double baseU = double(std::max<std::size_t>(1, ctx.baseUnitCount));
        const uint64_t maxAllowedActiveOps = static_cast<uint64_t>(
            std::llround(double(initActiveOps) * (1.0 + std::max(0.0, ctx.maxOpRepGrowth))));
        const int64_t maxAllowedExports = static_cast<int64_t>(
            std::llround(double(std::max<int64_t>(1, initExports)) * (1.0 + std::max(0.0, ctx.maxExportGrowth))));
        const int64_t maxAllowedRemoteBits = std::max<int64_t>(
            initRemoteBits + 131072,
            static_cast<int64_t>(std::llround(double(initRemoteBits) * (1.0 + std::max(0.0, ctx.maxRemoteBitsGrowth)))));

        std::vector<std::array<double, 3>> curP1 = ctx.islP1;
        std::vector<std::array<double, 3>> curSum = ctx.islSum;
        std::vector<std::array<double, 3>> alpha(p);
        std::vector<std::array<double, 3>> alphaDst(p);
        std::vector<std::array<double, 3>> ticksPerGuide(p);
        const double invB = 1.0 / double(std::max<uint32_t>(1u, ctx.lanesPerIsland));
        for (std::size_t c = 0; c < p; ++c) {
            for (std::size_t w = 0; w < nWl; ++w) {
                alpha[c][w] = curSum[c][w] > 1e-6 ? (curP1[c][w] / curSum[c][w]) : invB;
                alphaDst[c][w] = std::max(alpha[c][w], invB);
                ticksPerGuide[c][w] = (initGuideLive[c] > 1e-6) ? (curSum[c][w] / initGuideLive[c]) : 1.0;
            }
        }

        // Wave 11 (P11C-2): Multi-scenario stochastic state (K aligned windows across CM/MB/LX).
        const std::size_t nScen = ctx.numScenarios;
        const bool hasStochScen = nScen > 0 && ctx.scenProb.size() == nScen &&
                                  ctx.scenIslP1.size() == p * nScen &&
                                  ctx.scenIslSum.size() == p * nScen &&
                                  ctx.vertScenTick.size() == nVerts * nScen;
        std::vector<double> curScenP1 = hasStochScen ? ctx.scenIslP1 : std::vector<double>{};
        std::vector<double> curScenSum = hasStochScen ? ctx.scenIslSum : std::vector<double>{};
        std::vector<double> scenAlpha(hasStochScen ? p * nScen : 0, invB);
        std::vector<double> scenAlphaDst(hasStochScen ? p * nScen : 0, invB);
        std::vector<double> scenTicksPerGuide(hasStochScen ? p * nScen : 0, 1.0);
        std::array<double, 3> scenWlProbSum{0.0, 0.0, 0.0};
        std::vector<std::array<uint32_t, 3>> top3Scen(hasStochScen ? nScen : 0);
        std::vector<double> scenTailShare(p, 0.0);
        std::vector<double> scenQ(hasStochScen ? p * nScen : 0, 0.0);
        auto refreshStochMeta = [&]() {
            if (!hasStochScen) return;
            std::ranges::fill(scenTailShare, 0.0);
            for (std::size_t k = 0; k < nScen; ++k) {
                std::array<uint32_t, 3> bIdx{0, none, none};
                std::array<double, 3> bVal{-1.0, -1.0, -1.0};
                for (uint32_t c = 0; c < p; ++c) {
                    const double v = curScenP1[c * nScen + k];
                    if (v > bVal[0]) {
                        bVal[2] = bVal[1]; bIdx[2] = bIdx[1];
                        bVal[1] = bVal[0]; bIdx[1] = bIdx[0];
                        bVal[0] = v; bIdx[0] = c;
                    } else if (v > bVal[1]) {
                        bVal[2] = bVal[1]; bIdx[2] = bIdx[1];
                        bVal[1] = v; bIdx[1] = c;
                    } else if (v > bVal[2]) {
                        bVal[2] = v; bIdx[2] = c;
                    }
                }
                top3Scen[k] = bIdx;
                scenTailShare[bIdx[0]] += ctx.scenProb[k];
                // Softmax island criticality q_{c,k} for tail-participation pressure ranking.
                const double tau = std::max(100.0, bVal[0] * 0.04);
                double z = 0.0;
                for (uint32_t c = 0; c < p; ++c) {
                    const double e = std::exp((curScenP1[c * nScen + k] - bVal[0]) / tau);
                    scenQ[c * nScen + k] = e;
                    z += e;
                }
                if (z > 1e-12)
                    for (uint32_t c = 0; c < p; ++c) scenQ[c * nScen + k] /= z;
            }
        };
        if (hasStochScen) {
            for (std::size_t k = 0; k < nScen; ++k) {
                const uint8_t w = k < ctx.scenWl.size() && ctx.scenWl[k] < 3 ? ctx.scenWl[k] : 0u;
                scenWlProbSum[w] += ctx.scenProb[k];
                for (std::size_t c = 0; c < p; ++c) {
                    const double s = curScenSum[c * nScen + k];
                    const double p1v = curScenP1[c * nScen + k];
                    scenAlpha[c * nScen + k] = s > 1e-6 ? (p1v / s) : invB;
                    scenAlphaDst[c * nScen + k] = std::max(scenAlpha[c * nScen + k], invB);
                    scenTicksPerGuide[c * nScen + k] = initGuideLive[c] > 1e-6 ? (s / initGuideLive[c]) : 1.0;
                }
            }
            refreshStochMeta();
        }

        auto blendP1Of = [&](uint32_t c) -> double {
            double b = 0.0;
            for (std::size_t w = 0; w < nWl; ++w) b += ctx.wlWeights[w] * curP1[c][w];
            return b;
        };
        auto ratioOf = [&](const std::vector<std::array<double, 3>>& arr) -> double {
            double bSum = 0.0, bMax = 0.0;
            for (std::size_t c = 0; c < p; ++c) {
                double v = 0.0;
                for (std::size_t w = 0; w < nWl; ++w) v += ctx.wlWeights[w] * arr[c][w];
                bSum += v;
                if (v > bMax) bMax = v;
            }
            const double bMean = bSum / double(p);
            return bMean > 1e-6 ? (bMax / bMean) : 1.0;
        };
        const double initRatio = ratioOf(curP1);

        std::vector<std::pair<double, double>> scenSortBuf(hasStochScen ? nScen : 0);
        auto evalStochObjWith = [&](uint32_t cA, std::span<const double> pA,
                                    uint32_t cB, std::span<const double> pB) -> double {
            double eMax = 0.0;
            std::array<double, 3> wlSum{0.0, 0.0, 0.0};
            for (std::size_t k = 0; k < nScen; ++k) {
                double mx = 0.0;
                if (cA != none) mx = std::max(mx, pA[k]);
                if (cB != none) mx = std::max(mx, pB[k]);
                for (uint32_t idx : top3Scen[k]) {
                    if (idx == none || idx == cA || idx == cB) continue;
                    mx = std::max(mx, curScenP1[idx * nScen + k]);
                    break;
                }
                const double pr = ctx.scenProb[k];
                eMax += pr * mx;
                const uint8_t w = k < ctx.scenWl.size() && ctx.scenWl[k] < 3 ? ctx.scenWl[k] : 0u;
                wlSum[w] += pr * mx;
                scenSortBuf[k] = {mx, pr};
            }
            // Exact upper-5% CVaR_0.95 over scenario maxima.
            std::ranges::sort(scenSortBuf, std::greater{}, [](const auto& kv) { return kv.first; });
            double tailMass = 0.0, tailWeighted = 0.0;
            constexpr double kTailAlpha = 0.05;
            for (const auto& [mx, pr] : scenSortBuf) {
                const double take = std::min(pr, kTailAlpha - tailMass);
                if (take <= 0.0) break;
                tailWeighted += take * mx;
                tailMass += take;
                if (tailMass >= kTailAlpha - 1e-9) break;
            }
            const double cvar95 = tailMass > 1e-9 ? (tailWeighted / tailMass) : eMax;
            double maxWl = 0.0;
            for (std::size_t w = 0; w < 3; ++w)
                if (scenWlProbSum[w] > 1e-9) maxWl = std::max(maxWl, wlSum[w] / scenWlProbSum[w]);
            return 0.65 * eMax + 0.25 * cvar95 + 0.10 * maxWl;
        };
        const double initStochJ = hasStochScen ? evalStochObjWith(none, {}, none, {}) : 0.0;

        auto evalObjWith = [&](uint32_t cA, const std::array<double, 3>& pA,
                               uint32_t cB, const std::array<double, 3>& pB) -> double {
            double obj = 0.0;
            for (std::size_t w = 0; w < nWl; ++w) {
                double sumW = 0.0, maxW = 0.0;
                for (uint32_t c = 0; c < p; ++c) {
                    const double v = (c == cA) ? pA[w] : ((c == cB) ? pB[w] : curP1[c][w]);
                    sumW += v;
                    if (v > maxW) maxW = v;
                }
                const double meanW = sumW / double(p);
                double varPen = 0.0;
                if (meanW > 1e-6) {
                    const double thresh = meanW * 1.02;
                    for (uint32_t c = 0; c < p; ++c) {
                        const double v = (c == cA) ? pA[w] : ((c == cB) ? pB[w] : curP1[c][w]);
                        if (v > thresh) {
                            const double d = v - thresh;
                            varPen += (d * d) / meanW;
                        }
                    }
                }
                obj += ctx.wlWeights[w] * (maxW + 1.0 * varPen);
            }
            return obj;
        };

        auto updateWarm = [&](uint32_t root, uint32_t c, bool add, uint64_t& outOps, double& outLive) {
            if (trackExports && add) {
                for (uint32_t sid : ctx.rootOwnedStates[root]) {
                    if (sid >= ctx.numTrackedStates) continue;
                    const uint64_t oldRem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    stateOwner[sid] = c;
                    const uint64_t newRem = readerMask[sid] & ~(uint64_t{1} << c);
                    const int64_t dExp = int64_t(newRem != 0ull) - int64_t(oldRem != 0ull);
                    const int64_t dRem = int64_t(std::popcount(newRem)) - int64_t(std::popcount(oldRem));
                    totalExportedStates += dExp;
                    totalRemoteBits += dRem * static_cast<int64_t>(ctx.stateBitWidth[sid]);
                    if (hasP23Weights) {
                        totalP2Score += double(dExp) * ctx.stateP2Weight[sid];
                        totalP3Score += double(dRem) * ctx.stateP3Weight[sid];
                    }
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
                    const int64_t dExp = int64_t(newRem != 0ull) - int64_t(oldRem != 0ull);
                    const int64_t dRem = int64_t(std::popcount(newRem)) - int64_t(std::popcount(oldRem));
                    totalExportedStates += dExp;
                    totalRemoteBits += dRem * static_cast<int64_t>(ctx.stateBitWidth[sid]);
                    if (hasP23Weights) {
                        totalP2Score += double(dExp) * ctx.stateP2Weight[sid];
                        totalP3Score += double(dRem) * ctx.stateP3Weight[sid];
                    }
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
        std::vector<double> grpScenTickBuf(hasStochScen ? nScen : 0, 0.0);
        std::vector<double> newSrcScenP1Buf(hasStochScen ? nScen : 0, 0.0);
        std::vector<double> newSrcScenSumBuf(hasStochScen ? nScen : 0, 0.0);
        std::vector<double> newDstScenP1Buf(hasStochScen ? nScen : 0, 0.0);
        std::vector<double> newDstScenSumBuf(hasStochScen ? nScen : 0, 0.0);
        std::vector<double> bestSrcScenP1Buf(hasStochScen ? nScen : 0, 0.0);
        std::vector<double> bestDstScenP1Buf(hasStochScen ? nScen : 0, 0.0);
        std::vector<double> bestSrcScenSumBuf(hasStochScen ? nScen : 0, 0.0);
        std::vector<double> bestDstScenSumBuf(hasStochScen ? nScen : 0, 0.0);

        auto tryMoveGroup = [&](std::span<const uint32_t> group, double maxRepMult,
                                std::size_t& movedVerts, std::size_t& movedGroups,
                                bool colocMode = false) -> bool {
            if (group.empty()) return false;
            const uint32_t src = part[group.front()];
            for (uint32_t v : group) {
                if (part[v] != src) return false;
                if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) return false;
            }
            std::array<double, 3> grpTick{0.0, 0.0, 0.0};
            double grpBlendTick = 0.0;
            for (uint32_t v : group) {
                for (std::size_t w = 0; w < nWl; ++w) {
                    grpTick[w] += ctx.vertexTick[v][w];
                    grpBlendTick += ctx.wlWeights[w] * ctx.vertexTick[v][w];
                }
            }
            if (hasStochScen) {
                std::ranges::fill(grpScenTickBuf, 0.0);
                for (uint32_t v : group) {
                    const float* row = ctx.vertScenTick.data() + static_cast<std::size_t>(v) * nScen;
                    for (std::size_t k = 0; k < nScen; ++k) grpScenTickBuf[k] += double(row[k]);
                }
            }
            if (!colocMode && grpBlendTick <= 1e-6) return false;

            std::array<double, 3> meanW{0.0, 0.0, 0.0};
            double meanBlend = 0.0;
            for (uint32_t c = 0; c < p; ++c) {
                for (std::size_t w = 0; w < nWl; ++w) meanW[w] += curP1[c][w];
                meanBlend += blendP1Of(c);
            }
            for (std::size_t w = 0; w < nWl; ++w) meanW[w] /= double(p);
            meanBlend /= double(p);
            const double srcBlend = blendP1Of(src);
            if (!colocMode) {
                bool srcOver = srcBlend > meanBlend * 1.02 ||
                               (hasStochScen && scenTailShare[src] > 1.15 / double(p));
                if (!srcOver) {
                    for (std::size_t w = 0; w < nWl; ++w)
                        if (curP1[src][w] > meanW[w] * 1.04) { srcOver = true; break; }
                }
                if (!srcOver) return false;
            }

            // Eligible destinations: underloaded islands (or low-tail-share islands in stochastic mode).
            uint64_t candidates = 0;
            for (uint32_t dst = 0; dst < p; ++dst) {
                if (dst == src) continue;
                if (colocMode) {
                    if (blendP1Of(dst) < meanBlend * 1.04)
                        candidates |= (uint64_t{1} << dst);
                } else {
                    if ((blendP1Of(dst) < meanBlend * 1.015 && blendP1Of(dst) < srcBlend * 0.96) ||
                        (hasStochScen && scenTailShare[dst] < 0.80 / double(p) && blendP1Of(dst) < meanBlend * 1.02))
                        candidates |= (uint64_t{1} << dst);
                }
            }
            if (!candidates) return false;

            // Compute exact full cone ops & live mass of group once via BFS.
            if (!++stamp) { std::ranges::fill(seen, 0); ++stamp; }
            uint64_t fullConeOps = 0;
            double fullConeLive = 0.0;
            work_.clear();
            for (uint32_t v : group)
                work_.insert(work_.end(), roots_[v].begin(), roots_[v].end());
            while (!work_.empty()) {
                const auto op = work_.back();
                work_.pop_back();
                if (seen[op] == stamp) continue;
                seen[op] = stamp;
                ++fullConeOps;
                fullConeLive += opLiveOf(op);
                work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
            }
            if (fullConeOps == 0) return false;

            const double baseObj = hasStochScen
                ? (evalStochObjWith(none, {}, none, {}) + 0.15 * evalObjWith(none, {}, none, {}))
                : evalObjWith(none, {}, none, {});
            const uint64_t opsBeforeRemove = totalActiveOps;
            const int64_t expBeforeRemove = totalExportedStates;
            const int64_t rbitsBeforeRemove = totalRemoteBits;
            const double p2BeforeRemove = totalP2Score;
            const double p3BeforeRemove = totalP3Score;
            uint64_t removedOps = 0;
            double removedLive = 0.0;
            for (uint32_t v : group)
                updateWarm(v, src, false, removedOps, removedLive);

            const double removedFrac = (fullConeLive > 1e-9)
                ? std::clamp(removedLive / fullConeLive, 0.0, 1.0)
                : std::clamp(double(removedOps) / double(fullConeOps), 0.0, 1.0);

            uint32_t best = src;
            double bestObj = baseObj;
            std::array<double, 3> bestSrcP1{}, bestDstP1{}, bestSrcSum{}, bestDstSum{};

            if (removedOps > 0 && (removedFrac > 0.05 || removedOps >= 32)) {
                std::array<double, 3> newSrcSum = curSum[src];
                std::array<double, 3> newSrcP1 = curP1[src];
                for (std::size_t w = 0; w < nWl; ++w) {
                    double dSum = grpTick[w] * removedFrac;
                    if (hasScen && initGuideLive[src] > 1e-6) {
                        // Clamp state-attributed ticks against actual op-level removedLive so
                        // co-packed 1-op registers never masquerade as multi-thousand-op cones!
                        const double guideSum = removedLive * ticksPerGuide[src][w];
                        dSum = std::clamp(dSum, guideSum * 0.5, guideSum * 2.0);
                    }
                    newSrcSum[w] = std::max(0.0, curSum[src][w] - dSum);
                    newSrcP1[w] = std::max(0.0, curP1[src][w] - dSum * alpha[src][w]);
                }
                if (hasStochScen) {
                    for (std::size_t k = 0; k < nScen; ++k) {
                        double dSum = grpScenTickBuf[k] * removedFrac;
                        if (hasScen && initGuideLive[src] > 1e-6) {
                            const double gSum = removedLive * scenTicksPerGuide[src * nScen + k];
                            dSum = std::clamp(dSum, gSum * 0.5, gSum * 2.0);
                        }
                        newSrcScenSumBuf[k] = std::max(0.0, curScenSum[src * nScen + k] - dSum);
                        newSrcScenP1Buf[k] = std::max(0.0, curScenP1[src * nScen + k] - dSum * scenAlpha[src * nScen + k]);
                    }
                }
                const double avgStat = double(std::accumulate(statLoad.begin(), statLoad.end(), uint64_t{})) / double(p);
                // Allow cool islands with large cold structures (e.g., I1 l2cache at 16.0k) to absorb
                // hot cones up to 1.85x avgStat (still well inside 32 MB CCD L3!).
                const uint64_t statCap = static_cast<uint64_t>(avgStat * 1.85);
                const uint64_t maxAddOps = static_cast<uint64_t>(std::ceil(double(removedOps) * maxRepMult)) + 8;

                if (!++stamp) { std::ranges::fill(seen, 0); ++stamp; }
                for (uint64_t bits = candidates; bits; bits &= bits - 1) {
                    const auto dst = std::countr_zero(bits);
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
                        const auto dst = std::countr_zero(missing);
                        ++deltaOpsCnt[dst];
                        deltaStat[dst] += sc;
                        deltaLive[dst] += lv;
                        if (deltaOpsCnt[dst] > maxAddOps || statLoad[dst] + deltaStat[dst] > statCap) {
                            activeCand &= ~(uint64_t{1} << dst);
                            continue;
                        }
                        if (trackExports && ctx.opReadState[op] != none)
                            deltaRawOps[dst].push_back(op);
                    }
                    work_.insert(work_.end(), inputs_[op].begin(), inputs_[op].end());
                }

                for (uint64_t bits = activeCand; bits; bits &= bits - 1) {
                    const auto dst = std::countr_zero(bits);
                    const int64_t netNewClones = static_cast<int64_t>(deltaOpsCnt[dst]) - static_cast<int64_t>(removedOps);
                    if (static_cast<int64_t>(opsBeforeRemove) + netNewClones > static_cast<int64_t>(maxAllowedActiveOps))
                        continue;

                    const double addedFrac = (fullConeLive > 1e-9)
                        ? std::clamp(deltaLive[dst] / fullConeLive, 0.0, 1.0)
                        : std::clamp(double(deltaOpsCnt[dst]) / double(fullConeOps), 0.0, 1.0);
                    std::array<double, 3> newDstSum = curSum[dst];
                    std::array<double, 3> newDstP1 = curP1[dst];
                    double newDstBlend = 0.0, newSrcBlend = 0.0;
                    bool overshoot = false;
                    for (std::size_t w = 0; w < nWl; ++w) {
                        double dSum = grpTick[w] * addedFrac;
                        if (hasScen && initGuideLive[src] > 1e-6) {
                            const double guideSum = deltaLive[dst] * ticksPerGuide[src][w];
                            dSum = std::clamp(dSum, guideSum * 0.5, guideSum * 2.0);
                        }
                        newDstSum[w] = curSum[dst][w] + dSum;
                        newDstP1[w] = curP1[dst][w] + dSum * alphaDst[dst][w];
                        newDstBlend += ctx.wlWeights[w] * newDstP1[w];
                        newSrcBlend += ctx.wlWeights[w] * newSrcP1[w];
                        if (newDstP1[w] > std::max(meanW[w] * 1.05, curP1[src][w] - 1.0))
                            overshoot = true;
                    }
                    if (overshoot || (!colocMode && newDstBlend > std::max(meanBlend * 1.03, newSrcBlend))) continue;
                    if (colocMode && newDstBlend > meanBlend * 1.045) continue;
                    if (hasStochScen) {
                        for (std::size_t k = 0; k < nScen; ++k) {
                            double dSum = grpScenTickBuf[k] * addedFrac;
                            if (hasScen && initGuideLive[src] > 1e-6) {
                                const double gSum = deltaLive[dst] * scenTicksPerGuide[src * nScen + k];
                                dSum = std::clamp(dSum, gSum * 0.5, gSum * 2.0);
                            }
                            newDstScenSumBuf[k] = curScenSum[dst * nScen + k] + dSum;
                            newDstScenP1Buf[k] = curScenP1[dst * nScen + k] + dSum * scenAlphaDst[dst * nScen + k];
                        }
                    }

                    int64_t candExports = totalExportedStates;
                    int64_t candRemoteBits = totalRemoteBits;
                    double candP2 = totalP2Score;
                    double candP3 = totalP3Score;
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
                            // P10C-1 Hard Guard: NEVER newly export an unexported heavy array (>=128p or >=512B)!
                            if (hasNoNewExp && ctx.stateNoNewExport[sid] && oldRem == 0ull && newRem != 0ull) {
                                violatesHeavyArrayGuard = true;
                                break;
                            }
                            const int64_t dExp = int64_t(newRem != 0ull) - int64_t(oldRem != 0ull);
                            const int64_t dRem = int64_t(std::popcount(newRem)) - int64_t(std::popcount(oldRem));
                            candExports += dExp;
                            candRemoteBits += dRem * static_cast<int64_t>(ctx.stateBitWidth[sid]);
                            if (hasP23Weights) {
                                candP2 += double(dExp) * ctx.stateP2Weight[sid];
                                candP3 += double(dRem) * ctx.stateP3Weight[sid];
                            }
                        }
                    }
                    if (violatesHeavyArrayGuard) continue;
                    if (candExports > maxAllowedExports || candRemoteBits > maxAllowedRemoteBits) continue;
                    if (colocMode && (candP2 + candP3) >= (p2BeforeRemove + p3BeforeRemove) - 1e-3) continue;

                    const double clonePen = double(std::max<int64_t>(0, netNewClones)) * 0.015;
                    // Joint Bilevel p1 + p2 + p3 objective (rewards negative p2/p3 delta = export co-location!).
                    const double p23DeltaTicks = hasP23Weights
                        ? ((candP2 - p2BeforeRemove) * p2TickPerUnit + (candP3 - p3BeforeRemove) * p3TickPerUnit)
                        : (double(std::max<int64_t>(0, candExports - expBeforeRemove)) * 0.25 +
                           double(std::max<int64_t>(0, candRemoteBits - rbitsBeforeRemove)) * 0.0003);
                    const double p1Obj = hasStochScen
                        ? (evalStochObjWith(src, newSrcScenP1Buf, dst, newDstScenP1Buf) +
                           0.15 * evalObjWith(src, newSrcP1, dst, newDstP1))
                        : evalObjWith(src, newSrcP1, dst, newDstP1);
                    const double candObj = p1Obj + clonePen + p23DeltaTicks;
                    if (candObj + 1e-4 < bestObj) {
                        bestObj = candObj;
                        best = dst;
                        bestSrcP1 = newSrcP1;
                        bestDstP1 = newDstP1;
                        bestSrcSum = newSrcSum;
                        bestDstSum = newDstSum;
                        if (hasStochScen) {
                            bestSrcScenP1Buf = newSrcScenP1Buf;
                            bestDstScenP1Buf = newDstScenP1Buf;
                            bestSrcScenSumBuf = newSrcScenSumBuf;
                            bestDstScenSumBuf = newDstScenSumBuf;
                        }
                    }
                }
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
                curP1[src] = bestSrcP1;
                curP1[best] = bestDstP1;
                curSum[src] = bestSrcSum;
                curSum[best] = bestDstSum;
                if (hasStochScen) {
                    std::copy(bestSrcScenP1Buf.begin(), bestSrcScenP1Buf.end(), curScenP1.begin() + src * nScen);
                    std::copy(bestDstScenP1Buf.begin(), bestDstScenP1Buf.end(), curScenP1.begin() + best * nScen);
                    std::copy(bestSrcScenSumBuf.begin(), bestSrcScenSumBuf.end(), curScenSum.begin() + src * nScen);
                    std::copy(bestDstScenSumBuf.begin(), bestDstScenSumBuf.end(), curScenSum.begin() + best * nScen);
                    refreshStochMeta();
                }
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

        // Rank vertices by Astra tail-participation pressure (if K-scenario) or blend silicon tick.
        Indices order(nVerts);
        std::iota(order.begin(), order.end(), 0u);
        auto vBlendTick = [&](uint32_t v) {
            if (hasStochScen) {
                const uint32_t c = part[v];
                const float* row = ctx.vertScenTick.data() + static_cast<std::size_t>(v) * nScen;
                double press = 0.0;
                for (std::size_t k = 0; k < nScen; ++k)
                    press += ctx.scenProb[k] * scenQ[c * nScen + k] * double(row[k]);
                return press;
            }
            double s = 0.0;
            for (std::size_t w = 0; w < nWl; ++w) s += ctx.wlWeights[w] * ctx.vertexTick[v][w];
            return s;
        };
        std::ranges::stable_sort(order, std::greater{}, vBlendTick);

        std::size_t totalMovedVerts = 0, totalMovedGroups = 0;
        const std::array<double, 6> repSchedule{1.10, 1.20, 1.35, 1.50, 1.65, 1.80};
        auto stochImbalance = [&]() -> double {
            if (!hasStochScen) return ratioOf(curP1);
            double eRatio = 0.0;
            for (std::size_t k = 0; k < nScen; ++k) {
                double sumK = 0.0, maxK = 0.0;
                for (uint32_t c = 0; c < p; ++c) {
                    const double v = curScenP1[c * nScen + k];
                    sumK += v;
                    if (v > maxK) maxK = v;
                }
                const double meanK = sumK / double(p);
                if (meanK > 1e-6) eRatio += ctx.scenProb[k] * (maxK / meanK);
                else eRatio += ctx.scenProb[k];
            }
            return std::max(eRatio, ratioOf(curP1));
        };
        auto needsBalance = [&]() -> bool {
            return stochImbalance() > ctx.targetRatio;
        };

        // Phase B1: Coherent RTL Sub-Module Hierarchy Moves (depths 8, 7, 6, 5, 9 on overloaded islands).
        // Moves whole low-cut hardware blocks (e.g., prefetcher, sbuffer, LoadUnit, ctrlBlock/vecRegion
        // sub-blocks) atomically together so internal cones move with ~0% opRep and minimal/negative exports!
        if (ctx.vertexSymbol.size() == nVerts && needsBalance()) {
            auto prefixAtDepth = [](const std::string& sym, unsigned depth) -> std::string_view {
                std::size_t pos = 0;
                for (unsigned d = 0; d < depth; ++d) {
                    const auto next = sym.find('$', pos);
                    if (next == std::string::npos) return std::string_view(sym);
                    pos = next + 1;
                }
                return std::string_view(sym).substr(0, pos > 0 ? pos - 1 : 0);
            };
            for (const double modRepMult : {1.35, 2.00, 3.00}) {
                for (const unsigned depth : {8u, 7u, 6u, 5u, 9u}) {
                    if (!needsBalance() || totalMovedVerts >= ctx.maxMovedVertices) break;
                    // Group vertices by (currentIsland, hierarchyPrefix) so each cluster lives on one island.
                    std::unordered_map<std::string, std::vector<uint32_t>> modGroups;
                    for (uint32_t v = 0; v < nVerts; ++v) {
                        if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) continue;
                        if (ctx.vertexSymbol[v].empty()) continue;
                        const auto pfx = prefixAtDepth(ctx.vertexSymbol[v], depth);
                        if (pfx.empty()) continue;
                        std::string key = std::to_string(part[v]) + "|" + std::string(pfx);
                        modGroups[std::move(key)].push_back(v);
                    }
                    std::vector<std::pair<double, std::vector<uint32_t>>> rankedMods;
                    rankedMods.reserve(modGroups.size());
                    for (auto& [k, verts] : modGroups) {
                        if (verts.size() < 2 || verts.size() > 4500) continue;
                        double ts = 0.0;
                        for (uint32_t v : verts) ts += vBlendTick(v);
                        if (ts > 1e-3) rankedMods.emplace_back(ts, std::move(verts));
                    }
                    std::ranges::stable_sort(rankedMods, std::greater{}, [](const auto& kv) { return kv.first; });
                    for (const auto& [ts, verts] : rankedMods) {
                        (void)ts;
                        if (!needsBalance() || totalMovedVerts >= ctx.maxMovedVertices) break;
                        tryMoveGroup(verts, modRepMult, totalMovedVerts, totalMovedGroups);
                    }
                }
            }
        }

        // Phase A: Single-vertex surgical boundary moves (strictly low-replication first).
        for (unsigned pass = 0; pass < repSchedule.size(); ++pass) {
            if (!needsBalance() || totalMovedVerts >= ctx.maxMovedVertices) break;
            std::size_t passMoved = 0;
            for (uint32_t v : order) {
                if (!needsBalance() || totalMovedVerts >= ctx.maxMovedVertices) break;
                const uint32_t one[1] = {v};
                if (tryMoveGroup(one, repSchedule[pass], totalMovedVerts, totalMovedGroups))
                    ++passMoved;
            }
            // Phase B: Sibling-cone micro-cluster moves (2..32 vertices sharing a private hyperedge
            // on an overloaded island — moves the entire shared combinational cone together with ~0 clones!).
            if (needsBalance() && totalMovedVerts < ctx.maxMovedVertices && pass >= 1) {
                std::vector<std::pair<double, uint32_t>> candEdges;
                for (uint32_t e = 0; e < h.edges.size(); ++e) {
                    const auto& en = h.edges[e].nodes;
                    if (en.size() < 2 || en.size() > 32) continue;
                    // Check if all pins sit on one overloaded island with no pinned giant arrays.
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
                    if (!needsBalance() || totalMovedVerts >= ctx.maxMovedVertices || triedClus >= 256)
                        break;
                    ++triedClus;
                    if (tryMoveGroup(h.edges[e].nodes, repSchedule[pass], totalMovedVerts, totalMovedGroups))
                        ++passMoved;
                }
            }
            if (passMoved == 0 && pass >= 2) break;
        }

        // Phase C (P10C-1 / P11C-2): Hot-Export Pull-Back / Shadow-Traffic Co-Location Pass.
        // Pulls already-cut heavy arrays (e.g., topdownCancelTimeFixVec 6.4KB @ p=1.0) & high-toggle
        // exported states onto their reader island whenever dst stays <= 1.045x mean!
        std::size_t colocMoved = 0;
        if (ctx.allowExportColoc && hasP23Weights && totalMovedVerts < ctx.maxMovedVertices) {
            std::vector<std::pair<double, uint32_t>> hotExpVerts;
            for (uint32_t v = 0; v < nVerts; ++v) {
                if (v < ctx.pinnedVertex.size() && ctx.pinnedVertex[v]) continue;
                double hotScore = 0.0;
                for (uint32_t sid : ctx.rootOwnedStates[v]) {
                    if (sid >= ctx.numTrackedStates) continue;
                    const uint64_t rem = readerMask[sid] & ~(uint64_t{1} << stateOwner[sid]);
                    if (rem == 0ull) continue;
                    hotScore += ctx.stateP2Weight[sid] * p2TickPerUnit +
                                double(std::popcount(rem)) * ctx.stateP3Weight[sid] * p3TickPerUnit;
                }
                if (hotScore >= 0.5) hotExpVerts.emplace_back(hotScore, v);
            }
            std::ranges::stable_sort(hotExpVerts, std::greater{}, [](const auto& kv) { return kv.first; });
            std::size_t triedColoc = 0;
            for (const auto& [hs, v] : hotExpVerts) {
                (void)hs;
                if (totalMovedVerts >= ctx.maxMovedVertices || triedColoc >= 2000) break;
                ++triedColoc;
                const uint32_t one[1] = {v};
                if (tryMoveGroup(one, 1.65, totalMovedVerts, totalMovedGroups, /*colocMode=*/true))
                    ++colocMoved;
            }
        }

        const double finRatio = ratioOf(curP1);
        const double finStochJ = hasStochScen ? evalStochObjWith(none, {}, none, {}) : 0.0;
        std::fprintf(stderr,
                     "[mtask-dbg-warmstart] moved=%zu(%zu grp, coloc=%zu) opRep=%.3fx->%.3fx exports=%lld->%lld remoteBits=%lld->%lld p2s=%.0f->%.0f p3s=%.0f->%.0f predMaxMean=%.3fx->%.3fx",
                     totalMovedVerts, totalMovedGroups, colocMoved,
                     double(initActiveOps) / baseU, double(totalActiveOps) / baseU,
                     static_cast<long long>(initExports), static_cast<long long>(totalExportedStates),
                     static_cast<long long>(initRemoteBits), static_cast<long long>(totalRemoteBits),
                     initP2Score, totalP2Score, initP3Score, totalP3Score,
                     initRatio, finRatio);
        if (hasStochScen)
            std::fprintf(stderr, " stochJ=%.0f->%.0f(K=%zu)", initStochJ, finStochJ, nScen);
        std::fprintf(stderr, " predP1=[");
        for (std::size_t c = 0; c < p; ++c)
            std::fprintf(stderr, "%s%.1fk", c ? "," : "", blendP1Of(static_cast<uint32_t>(c)) * 1e-3);
        std::fprintf(stderr, "]\n");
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

static bool hierRepCutEnvEnabled() noexcept {
    if (const char* v = std::getenv("GRHSIM_HIER_REPCUT"); v && v[0] != '\0') {
        const std::string_view sv(v);
        if (sv == "1" || sv == "true" || sv == "on") return true;
    }
    return false;
}

std::optional<HierGeometry> resolveHierGeometry(std::size_t simThreads, std::size_t physicalCcds) {
    if (!hierRepCutEnvEnabled()) return std::nullopt;
    if (simThreads <= 1 || simThreads > 256) return std::nullopt;
    const std::size_t P = std::max<std::size_t>(1, physicalCcds);
    if (simThreads % P != 0) return std::nullopt;
    const std::size_t L = simThreads / P;

    std::size_t I = P;
    if (const char* v = std::getenv("GRHSIM_HIER_ISLANDS"); v && v[0] != '\0') {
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

static Indices solveMtKaHyParOuter(const HyperGraph& h, std::span<const uint64_t> rawVW,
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
    if (auto opt = partitionHypergraphKm1(nv, offs, pins, ew, vw, C, imbalance, /*seed=*/0, /*threads=*/8, err))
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
    const bool useGuide = wantHier && model && model->sampleCount() > 0;
    guide::RepCutScenarioTable scenTbl;
    std::vector<uint32_t> opToUnitIdx;
    if (useGuide) {
        guide::RepCutCostOptions repOpts;
        repOpts.scenarios = 96;
        const bool physAux = [] {
            if (const char* v = std::getenv("GRHSIM_REPCUT_PHYS_AUX"); v && v[0] != '\0')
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
        const uint32_t statSz = guide::estimateEmissionSize(kind, guide::emissionSizeWidth(graph, op)).value_or(1);
        statCost[i] = statSz;
        if (useGuide && opToUnitIdx[i] < scenTbl.opLiveBlend.size()) {
            const double lv = scenTbl.estimatedLiveCost(opToUnitIdx[i]);
            cost[i] = (lv > 1e-6)
                ? static_cast<uint32_t>(std::min<uint64_t>(
                      UINT32_MAX / 4, std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(lv * 256.0)))))
                : 0u;
        } else {
            cost[i] = statSz;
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
        if (const char* v = std::getenv("GRHSIM_ARRAY_NO_CUT_BITS"); v && v[0] != '\0') {
            char* end = nullptr;
            const unsigned long long parsed = std::strtoull(v, &end, 10);
            if (end != v && *end == '\0') noCutBits = static_cast<uint64_t>(parsed);
        }
        if (noCutBits > 0) {
            std::vector<std::pair<uint64_t, uint32_t>> giantDecls;
            std::vector<uint8_t> isGiantDecl(size, 0u);
            for (auto op : graph.operations()) {
                if (state[op.index] == none) continue;
                const auto lt = dialect::grh::stateLogicalType(graph, op);
                if (!lt.shape.empty() && static_cast<uint64_t>(lt.width) >= noCutBits) {
                    giantDecls.emplace_back(static_cast<uint64_t>(lt.width), op.index);
                    isGiantDecl[op.index] = 1u;
                }
            }
            if (!giantDecls.empty()) {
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
                            const uint64_t w = useGuide ? static_cast<uint64_t>(cost[op.index]) : uint64_t{64};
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
                if (std::getenv("GRHSIM_MTASK_DEBUG") && std::getenv("GRHSIM_MTASK_DEBUG")[0] == '1') {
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
    for (auto op : units) if (vertex[op.index] != none) {
        auto v = remap[vertex[op.index]];
        const uint64_t w = useGuide ? static_cast<uint64_t>(cost[op.index]) : uint64_t{64};
        rawNodeW[v] += w;
        h.nodeWeights[v] += static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX / 8, w));
        roots[v].push_back(op.index);
        for (auto d : inputs[op.index]) users[d].push_back(v);
    }
    for (auto [v, i] : outputs) {
        const auto rv = remap[v];
        roots[rv].push_back(i);
        users[i].push_back(rv);
        rawNodeW[rv] += 64;
        h.nodeWeights[rv] += 64;
    }
    std::unordered_map<Indices, uint64_t, KeyHash> weights;
    std::vector<bool> saturated(size);
    const std::size_t satCap = useGuide ? 128u : 64u;
    const std::size_t dedupCap = useGuide ? 512u : 256u;
    for (auto op : std::views::reverse(units)) {
        const auto i = op.index;
        if (vertex[i] != none) continue;
        auto& dst = users[i];
        unique(dst);
        saturated[i] = saturated[i] || dst.size() > satCap;
        if (!saturated[i] && !dst.empty()) {
            const uint64_t opLiveW = useGuide ? static_cast<uint64_t>(cost[i]) : uint64_t{1};
            const uint64_t opEdgeW = useGuide ? std::max<uint64_t>(statCost[i], opLiveW) : uint64_t{1};
            for (auto n : dst) {
                const uint64_t addW = useGuide ? (opLiveW / dst.size()) : (64 / dst.size());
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
                        if (useGuide) {
                            const double tr = model->stateToggleRatePerCycle(decl);
                            const uint64_t bytes = std::max<uint64_t>(1, (static_cast<uint64_t>(lt.width) + 7) / 8);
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

    // Phase-9/11 P9C-1 / P11C-2: Optional Warm-Start Island Assignment & Stochastic Scenario Loader.
    const char* warmAssignPath = wantHier ? std::getenv("GRHSIM_WARMSTART_ISLAND_ASSIGN") : nullptr;
    const char* warmTicksPath = wantHier ? std::getenv("GRHSIM_WARMSTART_STATE_TICKS") : nullptr;
    const char* warmScenPath = wantHier ? std::getenv("GRHSIM_WARMSTART_SCENARIOS") : nullptr;
    const char* warmTargetsEnv = wantHier ? std::getenv("GRHSIM_WARMSTART_ISLAND_TARGETS") : nullptr;
    const bool hasWarmAssign = warmAssignPath && warmAssignPath[0] != '\0';
    const bool hasWarmScen = warmScenPath && warmScenPath[0] != '\0';
    const bool hasWarmTicks = hasWarmScen ||
                              (warmTicksPath && warmTicksPath[0] != '\0') ||
                              (warmTargetsEnv && warmTargetsEnv[0] != '\0');
    bool usedWarmStart = false;
    Indices part;
    if (hasWarmAssign) {
        std::ifstream fin(warmAssignPath);
        if (!fin)
            throw std::runtime_error(std::string("Failed to open GRHSIM_WARMSTART_ISLAND_ASSIGN: ") + warmAssignPath);
        std::unordered_map<std::string, uint32_t> symToIsl;
        std::unordered_map<std::string, uint32_t> opSymToIsl;
        std::unordered_map<std::string, uint32_t> valSymToIsl;
        std::unordered_map<uint32_t, uint32_t> vertIdxToIsl;
        std::string line;
        while (std::getline(fin, line)) {
            if (line.empty()) continue;
            if (line[0] == '#') {
                std::istringstream hdr(line);
                std::string tag;
                uint32_t fileIslands = 0;
                if (hdr >> tag >> fileIslands && tag == "#islands" && fileIslands != p) {
                    throw std::runtime_error("GRHSIM_WARMSTART_ISLAND_ASSIGN #islands (" +
                                             std::to_string(fileIslands) + ") != active islands (" +
                                             std::to_string(p) + ")");
                }
                continue;
            }
            std::string sym;
            uint32_t isl = 0;
            const auto tab = line.find('\t');
            if (tab != std::string::npos) {
                sym = line.substr(0, tab);
                isl = static_cast<uint32_t>(std::strtoul(line.c_str() + tab + 1, nullptr, 10));
            } else {
                std::istringstream ls(line);
                if (!(ls >> sym >> isl)) continue;
            }
            if (isl >= p) continue;
            if (sym.starts_with("@OP:")) opSymToIsl[sym.substr(4)] = isl;
            else if (sym.starts_with("@VAL:")) valSymToIsl[sym.substr(5)] = isl;
            else if (sym.starts_with("@V:")) {
                const uint32_t vid = static_cast<uint32_t>(std::strtoul(sym.c_str() + 3, nullptr, 10));
                vertIdxToIsl[vid] = isl;
            } else symToIsl[std::move(sym)] = isl;
        }
        const std::size_t nVerts = h.nodeWeights.size();
        part.assign(nVerts, none);
        std::vector<std::vector<uint32_t>> votes(nVerts, std::vector<uint32_t>(p, 0u));
        std::size_t matchedStates = 0, totalStates = 0, matchedNonState = 0;
        for (auto op : graph.operations()) {
            if (state[op.index] == none) continue;
            ++totalStates;
            const auto sym = graph.symbolText(graph.operationSymbol(op));
            if (sym.empty()) continue;
            const auto it = symToIsl.find(std::string(sym));
            if (it != symToIsl.end()) {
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
        // Match non-state vertices (DPI/external calls, output roots) via saved @OP:/@VAL:/@V: keys.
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
        // Place any still-unassigned non-state vertices by max incident hyperedge weight.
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
    } else {
        part = wantHier ? solveMtKaHyParOuter(h, rawNodeW, rawEdgeW, p, /*imbalance=*/0.03) : solve(h, p);
    }

    Closures closure(inputs, cost, roots, part, p);
    if (wantHier && hasWarmTicks) {
        const std::size_t nRoots = h.nodeWeights.size();
        std::vector<uint32_t> declToTracked(size, none);
        std::vector<std::vector<uint32_t>> rootOwnedStates(nRoots);
        std::vector<uint64_t> stateBitWidth;
        std::vector<double> stateP2Weight;
        std::vector<double> stateP3Weight;
        std::vector<uint8_t> stateNoNewExport;
        std::vector<uint32_t> stateWriteOps;
        std::unordered_map<std::string, uint32_t> symToVert;
        std::vector<std::string> vertexSymbol(nRoots);
        for (auto op : graph.operations()) {
            const uint32_t i = op.index;
            if (state[i] == none) continue;
            const uint32_t sid = static_cast<uint32_t>(stateBitWidth.size());
            declToTracked[i] = sid;
            const uint32_t rv = remap[state[i]];
            rootOwnedStates[rv].push_back(sid);
            stateBitWidth.push_back(dialect::grh::stateLogicalType(graph, op).width);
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
            }
        }
        // Wave 11 (P11C-2): Uncap shadow-traffic pricing up to 16 KB (co-locates e.g. topdownCancelTimeFixVec 6.4KB @ p=1.0).
        const bool shadowCost = [] {
            if (const char* v = std::getenv("GRHSIM_WARMSTART_SHADOW_COST"); v && v[0] != '\0')
                return std::string_view(v) != "0";
            return true;
        }();
        const uint64_t p3ByteCap = shadowCost ? uint64_t{16384} : uint64_t{1024};
        stateP2Weight.assign(stateBitWidth.size(), 1.0);
        stateP3Weight.assign(stateBitWidth.size(), 1.0);
        stateNoNewExport.assign(stateBitWidth.size(), 0u);
        for (auto op : graph.operations()) {
            const uint32_t i = op.index;
            if (state[i] == none || declToTracked[i] == none) continue;
            const uint32_t sid = declToTracked[i];
            const auto lt = dialect::grh::stateLogicalType(graph, op);
            const bool isArr = !lt.shape.empty();
            const uint64_t bytes = std::max<uint64_t>(1, (static_cast<uint64_t>(lt.width) + 7) / 8);
            const double tr = useGuide ? model->stateToggleRatePerCycle(op) : 0.05;
            const uint32_t nW = std::max<uint32_t>(1, stateWriteOps[sid]);
            if (isArr) {
                const uint64_t effB = std::min<uint64_t>(bytes, 8192);
                stateP2Weight[sid] = 24.0 + 0.5 * double(nW) + double(effB) / 16.0 +
                                     tr * (32.0 + double(nW) * 0.5 + double(effB) * 0.25);
                stateP3Weight[sid] = 0.5 + tr * 8.0 * (1.0 + double(std::min<uint64_t>(bytes, p3ByteCap)) / 64.0);
                // P10C-1 Hard Guard (#502): forbid newly exporting high-port (>=128p) or wide (>=512B) arrays!
                if (nW >= 128 || bytes >= 512) stateNoNewExport[sid] = 1u;
            } else {
                stateP2Weight[sid] = 1.0 + tr * 8.0;
                stateP3Weight[sid] = 0.25 + tr * 8.0 * (1.0 + double(bytes) / 64.0);
            }
        }
        std::vector<uint8_t> pinnedVertex(nRoots, 0u);
        for (uint32_t i = 0; i < size; ++i)
            if (protectedGiantDecl[i] && state[i] != none)
                pinnedVertex[remap[state[i]]] = 1u;

        Closures::WarmStartContext wctx;
        wctx.lanesPerIsland = hierGeom->lanesPerIsland;
        wctx.baseUnitCount = units.size();
        wctx.islP1.assign(p, {0.0, 0.0, 0.0});
        wctx.islSum.assign(p, {0.0, 0.0, 0.0});
        wctx.vertexTick.assign(nRoots, {0.0, 0.0, 0.0});
        wctx.vertexSymbol = std::move(vertexSymbol);
        wctx.pinnedVertex = pinnedVertex;
        wctx.opReadState = opReadState;
        wctx.rootOwnedStates = rootOwnedStates;
        wctx.stateBitWidth = stateBitWidth;
        wctx.stateP2Weight = stateP2Weight;
        wctx.stateP3Weight = stateP3Weight;
        wctx.stateNoNewExport = stateNoNewExport;
        wctx.numTrackedStates = stateBitWidth.size();

        auto parseEnvDouble = [](const char* name, double defVal, double lo, double hi) -> double {
            if (const char* v = std::getenv(name); v && v[0] != '\0') {
                char* end = nullptr;
                const double d = std::strtod(v, &end);
                if (end != v && std::isfinite(d)) return std::clamp(d, lo, hi);
            }
            return defVal;
        };
        wctx.maxOpRepGrowth = parseEnvDouble("GRHSIM_WARMSTART_MAX_OPREP_GROWTH", 0.015, 0.0, 0.20);
        wctx.maxExportGrowth = parseEnvDouble("GRHSIM_WARMSTART_MAX_EXPORT_GROWTH", 0.025, 0.0, 0.50);
        wctx.maxRemoteBitsGrowth = parseEnvDouble("GRHSIM_WARMSTART_MAX_RBITS_GROWTH", 0.20, 0.0, 2.0);
        wctx.targetRatio = parseEnvDouble("GRHSIM_WARMSTART_TARGET_RATIO", 1.06, 1.005, 2.0);
        if (const char* v = std::getenv("GRHSIM_WARMSTART_ALLOW_COLOC"); v && v[0] != '\0')
            wctx.allowExportColoc = std::string_view(v) != "0";
        if (const char* v = std::getenv("GRHSIM_WARMSTART_MAX_MOVES"); v && v[0] != '\0')
            wctx.maxMovedVertices = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 1, 200000);

        bool hasIslRows = false, hasStateRows = false;
        // Wave 11 (P11C-2): Parse multi-scenario #GrhWarmStartScenarios01 file (GRHSIM_WARMSTART_SCENARIOS).
        if (hasWarmScen) {
            std::ifstream sf(warmScenPath);
            if (!sf)
                throw std::runtime_error(std::string("Failed to open GRHSIM_WARMSTART_SCENARIOS: ") + warmScenPath);
            std::size_t declaredScen = 0;
            std::size_t scenRows = 0, stateScenRows = 0;
            std::vector<double> valsBuf;
            std::string line;
            auto ensureScenStorage = [&](std::size_t kNeeded) {
                if (wctx.numScenarios >= kNeeded) return;
                const std::size_t oldK = wctx.numScenarios;
                wctx.numScenarios = kNeeded;
                wctx.scenProb.resize(kNeeded, 0.0);
                wctx.scenWl.resize(kNeeded, 0u);
                std::vector<double> nextP1(p * kNeeded, 0.0);
                std::vector<double> nextSum(p * kNeeded, 0.0);
                for (uint32_t c = 0; c < p; ++c) {
                    for (std::size_t k = 0; k < oldK; ++k) {
                        nextP1[c * kNeeded + k] = wctx.scenIslP1[c * oldK + k];
                        nextSum[c * kNeeded + k] = wctx.scenIslSum[c * oldK + k];
                    }
                }
                wctx.scenIslP1.swap(nextP1);
                wctx.scenIslSum.swap(nextSum);
            };
            while (std::getline(sf, line)) {
                if (line.empty()) continue;
                if (line[0] == '#') {
                    std::istringstream hs(line);
                    std::string tag;
                    uint64_t val = 0;
                    if (hs >> tag >> val) {
                        if (tag == "#islands" && val != p) {
                            throw std::runtime_error("GRHSIM_WARMSTART_SCENARIOS #islands (" +
                                                     std::to_string(val) + ") != active islands (" +
                                                     std::to_string(p) + ")");
                        } else if (tag == "#scenarios" && val > 0 && val <= 4096) {
                            declaredScen = static_cast<std::size_t>(val);
                            ensureScenStorage(declaredScen);
                        }
                    }
                    continue;
                }
                if (line.size() >= 2 && (line[0] == 'W' || line[0] == 'R') && (line[1] == '\t' || line[1] == ' ')) {
                    // W\t<k>\t<wlIdx>\t<prob>\t<p1_0..p1_{p-1}>\t<sum_0..sum_{p-1}>
                    std::istringstream ls(line.substr(2));
                    std::size_t k = 0;
                    uint32_t wlIdx = 0;
                    double prob = 0.0;
                    if (!(ls >> k >> wlIdx >> prob)) continue;
                    if (k >= 4096) continue;
                    ensureScenStorage(k + 1);
                    wctx.scenProb[k] = std::max(0.0, prob);
                    wctx.scenWl[k] = static_cast<uint8_t>(std::min<uint32_t>(wlIdx, 2u));
                    for (uint32_t c = 0; c < p; ++c) {
                        double v = 0.0;
                        if (ls >> v) wctx.scenIslP1[c * wctx.numScenarios + k] = std::max(0.0, v);
                    }
                    for (uint32_t c = 0; c < p; ++c) {
                        double v = 0.0;
                        if (ls >> v) wctx.scenIslSum[c * wctx.numScenarios + k] = std::max(0.0, v);
                    }
                    ++scenRows;
                } else if (line.size() >= 2 && line[0] == 'S' && (line[1] == '\t' || line[1] == ' ')) {
                    // S\t<sym>\t<t_0..t_{K-1}>  (also accepts optional <origIsl> column before t_0)
                    if (wctx.numScenarios == 0) continue;
                    if (wctx.vertScenTick.empty())
                        wctx.vertScenTick.assign(nRoots * wctx.numScenarios, 0.0f);
                    const auto tab1 = line.find('\t', 2);
                    if (tab1 == std::string::npos) continue;
                    const std::string sym = line.substr(2, tab1 - 2);
                    const auto it = symToVert.find(sym);
                    if (it == symToVert.end()) continue;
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
                    const std::size_t nS = wctx.numScenarios;
                    std::size_t off = 0;
                    if (valsBuf.size() == nS + 1) off = 1; // skip optional origIsland column
                    else if (valsBuf.size() < nS) continue;
                    float* dstRow = wctx.vertScenTick.data() + static_cast<std::size_t>(it->second) * nS;
                    for (std::size_t k = 0; k < nS; ++k)
                        dstRow[k] += static_cast<float>(std::max(0.0, valsBuf[off + k]));
                    ++stateScenRows;
                }
            }
            if (wctx.numScenarios > 0 && scenRows > 0) {
                double pSum = 0.0;
                for (double pr : wctx.scenProb) pSum += pr;
                if (pSum > 1e-12) {
                    for (double& pr : wctx.scenProb) pr /= pSum;
                } else {
                    const double u = 1.0 / double(wctx.numScenarios);
                    std::ranges::fill(wctx.scenProb, u);
                }
                if (wctx.vertScenTick.empty())
                    wctx.vertScenTick.assign(nRoots * wctx.numScenarios, 0.0f);
                // Derive per-workload aggregate islP1/islSum/vertexTick from scenarios when standalone.
                std::array<double, 3> wlProb{0.0, 0.0, 0.0};
                std::size_t maxWl = 0;
                for (std::size_t k = 0; k < wctx.numScenarios; ++k) {
                    const std::size_t w = std::min<std::size_t>(wctx.scenWl[k], 2u);
                    wlProb[w] += wctx.scenProb[k];
                    if (wctx.scenProb[k] > 0.0) maxWl = std::max(maxWl, w);
                }
                wctx.numWorkloads = maxWl + 1;
                double wTot = 0.0;
                for (std::size_t w = 0; w < wctx.numWorkloads; ++w) wTot += wlProb[w];
                if (wTot > 1e-9) {
                    for (std::size_t w = 0; w < wctx.numWorkloads; ++w)
                        wctx.wlWeights[w] = wlProb[w] / wTot;
                }
                const std::size_t nS = wctx.numScenarios;
                for (uint32_t c = 0; c < p; ++c) {
                    for (std::size_t w = 0; w < wctx.numWorkloads; ++w) {
                        if (wlProb[w] <= 1e-12) continue;
                        double p1Acc = 0.0, sumAcc = 0.0;
                        for (std::size_t k = 0; k < nS; ++k) {
                            if (wctx.scenWl[k] != w) continue;
                            p1Acc += wctx.scenProb[k] * wctx.scenIslP1[c * nS + k];
                            sumAcc += wctx.scenProb[k] * wctx.scenIslSum[c * nS + k];
                        }
                        wctx.islP1[c][w] = p1Acc / wlProb[w];
                        wctx.islSum[c][w] = sumAcc / wlProb[w];
                    }
                }
                hasIslRows = true;
                if (stateScenRows > 0) {
                    for (std::size_t v = 0; v < nRoots; ++v) {
                        const float* row = wctx.vertScenTick.data() + v * nS;
                        for (std::size_t w = 0; w < wctx.numWorkloads; ++w) {
                            if (wlProb[w] <= 1e-12) continue;
                            double acc = 0.0;
                            for (std::size_t k = 0; k < nS; ++k) {
                                if (wctx.scenWl[k] != w) continue;
                                acc += wctx.scenProb[k] * double(row[k]);
                            }
                            wctx.vertexTick[v][w] = acc / wlProb[w];
                        }
                    }
                    hasStateRows = true;
                }
                std::fprintf(stderr,
                             "[mtask-dbg-warmstart-scen] file=%s scenarios=%zu wl=%zu stateRows=%zu\n",
                             warmScenPath, wctx.numScenarios, wctx.numWorkloads, stateScenRows);
            }
        }
        if (warmTicksPath && warmTicksPath[0] != '\0') {
            std::ifstream tf(warmTicksPath);
            if (!tf)
                throw std::runtime_error(std::string("Failed to open GRHSIM_WARMSTART_STATE_TICKS: ") + warmTicksPath);
            std::string line;
            while (std::getline(tf, line)) {
                if (line.empty()) continue;
                if (line[0] == '#') {
                    std::istringstream hs(line);
                    std::string tag;
                    if (hs >> tag && tag == "#workloads") {
                        std::size_t nw = 3;
                        double w0 = 0.45, w1 = 0.35, w2 = 0.20;
                        if (hs >> nw) {
                            wctx.numWorkloads = std::clamp<std::size_t>(nw, 1, 3);
                            if (hs >> w0) wctx.wlWeights[0] = w0;
                            if (hs >> w1) wctx.wlWeights[1] = w1;
                            if (hs >> w2) wctx.wlWeights[2] = w2;
                            double wSum = 0.0;
                            for (std::size_t k = 0; k < wctx.numWorkloads; ++k) wSum += wctx.wlWeights[k];
                            if (wSum > 1e-9)
                                for (std::size_t k = 0; k < wctx.numWorkloads; ++k) wctx.wlWeights[k] /= wSum;
                        }
                    }
                    continue;
                }
                if (line.size() >= 2 && line[0] == 'I' && (line[1] == '\t' || line[1] == ' ')) {
                    std::istringstream ls(line.substr(2));
                    uint32_t isl = 0;
                    double p0 = 0, p1 = 0, p2 = 0, s0 = 0, s1 = 0, s2 = 0;
                    if (ls >> isl >> p0 >> p1 >> p2 >> s0 >> s1 >> s2 && isl < p) {
                        wctx.islP1[isl] = {p0, p1, p2};
                        wctx.islSum[isl] = {s0, s1, s2};
                        hasIslRows = true;
                    }
                } else if (line.size() >= 2 && line[0] == 'S' && (line[1] == '\t' || line[1] == ' ')) {
                    // S\t<stateDeclSymbol>\t<origIsland>\t<tick_cm>\t<tick_mb>\t<tick_lx>[\t<tick_blend>]
                    std::string rest = line.substr(2);
                    const auto t1 = rest.find('\t');
                    if (t1 == std::string::npos) continue;
                    const std::string sym = rest.substr(0, t1);
                    std::istringstream ls(rest.substr(t1 + 1));
                    uint32_t origIsl = 0;
                    double t0 = 0, t1v = 0, t2 = 0;
                    if (ls >> origIsl >> t0 >> t1v >> t2) {
                        const auto it = symToVert.find(sym);
                        if (it != symToVert.end()) {
                            wctx.vertexTick[it->second][0] += std::max(0.0, t0);
                            wctx.vertexTick[it->second][1] += std::max(0.0, t1v);
                            wctx.vertexTick[it->second][2] += std::max(0.0, t2);
                            hasStateRows = true;
                        }
                    }
                }
            }
        }
        if (warmTargetsEnv && warmTargetsEnv[0] != '\0') {
            std::string s(warmTargetsEnv);
            for (char& ch : s) if (ch == ',' || ch == ';') ch = ' ';
            std::istringstream ts(s);
            for (uint32_t c = 0; c < p; ++c) {
                double val = 0.0;
                if (ts >> val && val > 0.0) {
                    wctx.islP1[c] = {val, val, val};
                    hasIslRows = true;
                }
            }
        }
        // Fallbacks when only S rows or only I rows are provided.
        if (hasStateRows && !hasIslRows) {
            for (std::size_t v = 0; v < nRoots; ++v)
                for (std::size_t w = 0; w < wctx.numWorkloads; ++w)
                    wctx.islSum[part[v]][w] += wctx.vertexTick[v][w];
            for (uint32_t c = 0; c < p; ++c)
                for (std::size_t w = 0; w < wctx.numWorkloads; ++w)
                    wctx.islP1[c][w] = wctx.islSum[c][w] / double(std::max<uint32_t>(1, hierGeom->lanesPerIsland));
        } else if (hasIslRows && !hasStateRows) {
            std::vector<double> islRaw(p, 0.0);
            for (std::size_t v = 0; v < nRoots; ++v) islRaw[part[v]] += double(std::max<uint64_t>(1, rawNodeW[v]));
            for (uint32_t c = 0; c < p; ++c)
                for (std::size_t w = 0; w < wctx.numWorkloads; ++w)
                    if (wctx.islSum[c][w] <= 1e-6)
                        wctx.islSum[c][w] = wctx.islP1[c][w] * double(std::max<uint32_t>(1, hierGeom->lanesPerIsland));
            for (std::size_t v = 0; v < nRoots; ++v) {
                const uint32_t c = part[v];
                const double frac = double(std::max<uint64_t>(1, rawNodeW[v])) / std::max(1.0, islRaw[c]);
                for (std::size_t w = 0; w < wctx.numWorkloads; ++w)
                    wctx.vertexTick[v][w] = wctx.islSum[c][w] * frac;
            }
        }
        closure.refineWarmStart(part, h, useGuide ? &scenTbl : nullptr, opToUnitIdx, statCost, wctx);
    } else if (usedWarmStart) {
        // Pure warm-start replay without ticks: preserve loaded assignment bit-for-bit!
    } else if (wantHier && useGuide && scenTbl.numScenarios > 0) {
        const bool cpAware = [] {
            if (const char* v = std::getenv("GRHSIM_REPCUT_CP_AWARE"); v && v[0] != '\0')
                return std::string_view(v) != "0";
            return true;
        }();
        std::vector<double> rootCpVal;
        std::vector<double> rootWriterMass;
        std::vector<uint32_t> opReadState;
        std::vector<std::vector<uint32_t>> rootOwnedStates;
        std::size_t numTrackedStates = 0;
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
            const std::size_t nRoots = h.nodeWeights.size();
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
            rootOwnedStates.resize(nRoots);
            for (uint32_t i = 0; i < size; ++i) {
                if (state[i] != none) {
                    const uint32_t sid = static_cast<uint32_t>(numTrackedStates++);
                    declToTracked[i] = sid;
                    rootOwnedStates[remap[state[i]]].push_back(sid);
                }
            }
            opReadState.assign(size, none);
            for (auto op : units) {
                if (isRead(graph.opKind(op))) {
                    const auto decl = stateDeclaration(graph, op);
                    if (decl.index < size) opReadState[op.index] = declToTracked[decl.index];
                }
            }
        }
        Closures::RefineContext rctx;
        rctx.lanesPerIsland = hierGeom->lanesPerIsland;
        rctx.rootCpVal = rootCpVal;
        rctx.rootWriterMass = rootWriterMass;
        rctx.opReadState = opReadState;
        rctx.rootOwnedStates = rootOwnedStates;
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
            if (wantHier && useGuide) {
                const double tr = model->stateToggleRatePerCycle(op);
                const uint64_t bytes = std::max<uint64_t>(1, (static_cast<uint64_t>(lt.width) + 7) / 8);
                const uint64_t effB = lt.shape.empty() ? bytes : std::min<uint64_t>(bytes, 256);
                w = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(tr * double(effB) * 1024.0 + double(effB))));
            }
            traffic[a * p + b] += w;
            traffic[b * p + a] += w;
        }
    }
    Indices lane(p);
    if (wantHier) {
        const bool wantExactPair = !usedWarmStart && [] {
            if (const char* v = std::getenv("GRHSIM_HIER_PAIRING"); v && v[0] != '\0')
                return std::string_view(v) != "identity";
            return true;
        }();
        if (wantExactPair && hierGeom->islandsPerPhysicalCcd() == 2 && hierGeom->physicalCcds > 1 && p <= 16) {
            lane = solvePhysicalPairing(traffic, p);
        } else {
            std::iota(lane.begin(), lane.end(), 0u);
        }
    } else {
        lane = groupWorkers(closure.load, traffic, schedule.cacheGroups);
    }

    // Phase-9 P9C-1: Optional canonical island assignment saver (#GrhIslandAssign01).
    if (wantHier) {
        if (const char* savePath = std::getenv("GRHSIM_SAVE_ISLAND_ASSIGN"); savePath && savePath[0] != '\0') {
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
            // so save->warmstart replay is 100.000% bit-exact across all vertices!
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
                throw std::runtime_error(std::string("Failed to open GRHSIM_SAVE_ISLAND_ASSIGN: ") + savePath);
            fout << "#GrhIslandAssign01\n#islands " << p << "\n";
            for (const auto& [sym, isl] : rows)
                fout << sym << '\t' << isl << '\n';
            std::fprintf(stderr, "[mtask-dbg-warmstart-save] file=%s rows=%zu (nonState=%zu) islands=%u\n",
                         savePath, rows.size(), nonStateRows, p);
        }
    }

    auto& cut = *(schedule.stateCut = std::make_shared<StateCut>());
    cut.hierarchical = wantHier;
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
            canonOrigOp[local.index] = op;
            canonOrigRes[local.index] = out;
            if (inheritGuide)
                clonedRecords.push_back({op, local, out, copy});
        }
    }
    cut.copies = replicas.size();

    // Phase-8 P8C-2: Selective Intra-Island Pure Critical DATA-Edge Cloning
    // Default OFF (opt-in via GRHSIM_ISLAND_CLONE=1): Wave 8.2 64T ablation showed
    // +967 t/c p1 overhead from unguided static cone cloning; kept behind flag for future
    // closed-loop replay-guided cloning.
    const bool wantIslandClone = wantHier && [] {
        if (const char* v = std::getenv("GRHSIM_ISLAND_CLONE"); v && v[0] != '\0') {
            const std::string_view sv(v);
            return sv == "1" || sv == "true" || sv == "on";
        }
        return false;
    }();
    if (wantIslandClone && !postCutOps.empty()) {
        std::size_t maxConeOps = 8, maxConeDepth = 4, topKPerIsl = 32;
        double budgetFrac = 0.005;
        if (const char* v = std::getenv("GRHSIM_ISLAND_CLONE_MAX_OPS"); v && v[0] != '\0')
            maxConeOps = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 1, 16);
        if (const char* v = std::getenv("GRHSIM_ISLAND_CLONE_MAX_DEPTH"); v && v[0] != '\0')
            maxConeDepth = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 1, 8);
        if (const char* v = std::getenv("GRHSIM_ISLAND_CLONE_TOPK"); v && v[0] != '\0')
            topKPerIsl = std::clamp<std::size_t>(std::strtoull(v, nullptr, 10), 1, 256);
        if (const char* v = std::getenv("GRHSIM_ISLAND_CLONE_BUDGET"); v && v[0] != '\0')
            budgetFrac = std::clamp(std::strtod(v, nullptr), 0.0, 0.03);
        const std::size_t opBudget = static_cast<std::size_t>(double(units.size()) * budgetFrac);

        if (opBudget > 0) {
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
                if (useGuide && orig && orig.index < opToUnitIdx.size() && opToUnitIdx[orig.index] != none)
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
            if (std::getenv("GRHSIM_MTASK_DEBUG") && std::getenv("GRHSIM_MTASK_DEBUG")[0] == '1') {
                std::fprintf(stderr, "[mtask-dbg-p8c2-clone] clonedCones=%zu addedOps=%zu budget=%zu\n",
                             clonedCones, addedOps, opBudget);
            }
        }
    }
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
    if (wantHier && std::getenv("GRHSIM_MTASK_DEBUG") && std::getenv("GRHSIM_MTASK_DEBUG")[0] == '1') {
        std::fprintf(stderr,
                     "[mtask-dbg-hier-repcut] C=%u B=%u units=%zu clones=%zu opRep=%.3fx",
                     cut.islandCount, cut.lanesPerIsland, units.size(), cut.copies,
                     double(units.size() + cut.copies) / double(std::max<std::size_t>(1, units.size())));
        if (useGuide && scenTbl.numScenarios > 0) {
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

static void planHierarchicalStateWorkers(const Graph& graph, Schedule& schedule, const guide::Model* model) {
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
            if (!row.writers.empty()) {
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
    for (uint32_t c = 0; c < C; ++c) {
        cut.islandTaskBegin[c] = static_cast<uint32_t>(plan.tasks.size());
        uint64_t islCP = 0;
        std::size_t islEdges = 0;
        planMTasksIsland(graph, schedule, islandNodes[c], c, cut.physicalCcdOfIsland(c), B, multiExportComp,
                         hasExportWriter, isExportedState, model, plan.tasks, newCompute,
                         &slices[c], &islCP, &islEdges, nodeExportCommitCost);
        plan.criticalPathCost = std::max(plan.criticalPathCost, islCP);
        plan.dagEdges += islEdges;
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
            if (hasModel) {
                const double tr = model->stateToggleRatePerCycle(row.declaration);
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

    if (std::getenv("GRHSIM_MTASK_DEBUG") && std::getenv("GRHSIM_MTASK_DEBUG")[0] == '1') {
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

void planStateWorkers(const Graph& graph, Schedule& schedule, const guide::Model* model) {
    auto& cut = *schedule.stateCut;
    if (cut.hierarchical) {
        planHierarchicalStateWorkers(graph, schedule, model);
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
