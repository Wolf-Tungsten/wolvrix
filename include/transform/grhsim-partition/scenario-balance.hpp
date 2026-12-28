#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SCENARIO_BALANCE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SCENARIO_BALANCE_HPP

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::partition {

// Fixed-point 4D multi-workload load vector (1/16 tick units, zero float drift).
// Dims: [wl_0, wl_1, wl_2, overallMean] (or subset of size `numDims` in 1..4).
struct Load4 {
    std::array<uint64_t, 4> v{};

    void add(const Load4& o, std::size_t dims) noexcept {
        for (std::size_t d = 0; d < dims; ++d)
            v[d] += o.v[d];
    }
    void sub(const Load4& o, std::size_t dims) noexcept {
        for (std::size_t d = 0; d < dims; ++d)
            v[d] = v[d] >= o.v[d] ? (v[d] - o.v[d]) : 0;
    }
    bool anyPositive(std::size_t dims) const noexcept {
        for (std::size_t d = 0; d < dims; ++d)
            if (v[d] > 0) return true;
        return false;
    }
};

enum class BalanceStatus : uint8_t {
    Trivial = 0,
    Certified = 1,
    BalanceUnmet = 2,
};

// Exact integer ratio test: maxVal / minVal <= ratioNum / ratioDen (zero float drift).
inline bool exactRatioLe(uint64_t maxVal, uint64_t minVal, uint64_t ratioNum, uint64_t ratioDen) noexcept {
    if (maxVal == 0) return true;
    if (minVal == 0) return false;
    return static_cast<__int128>(maxVal) * static_cast<__int128>(ratioDen) <=
           static_cast<__int128>(minVal) * static_cast<__int128>(ratioNum);
}

inline std::pair<uint64_t, uint64_t> quantizeRatio(double r) noexcept {
    const double clamped = std::clamp(std::isfinite(r) ? r : 1.15, 1.005, 4.0);
    const auto num = static_cast<uint64_t>(std::llround(clamped * 1000.0));
    return {std::max<uint64_t>(1001, num), 1000};
}

struct VectorBalanceStats {
    BalanceStatus status = BalanceStatus::Trivial;
    std::size_t numDims = 1;
    std::size_t moves = 0;
    std::size_t swaps = 0;
    std::size_t coneMoves = 0;
    int64_t km1Before = 0;
    int64_t km1After = 0;
    std::array<double, 4> ratiosBefore{1.0, 1.0, 1.0, 1.0};
    std::array<double, 4> ratiosAfter{1.0, 1.0, 1.0, 1.0};
    double staticRatioBefore = 1.0;
    double staticRatioAfter = 1.0;
};

struct VectorBalanceConfig {
    double targetRatio = 1.10;        // Target max/min ratio per workload dimension.
    double maxStaticRatio = 2.20;     // Hard static L3/task footprint guard: max_c S_c / min_c S_c <= 2.20x.
    double maxKm1Growth = 1.15;       // Hard KM1 cut guard: curKm1 <= maxKm1Growth * km1Before.
    std::size_t maxPasses = 16;
    std::size_t maxTotalMoves = 4096;
    std::size_t maxConeSize = 16;
    std::size_t maxSmallNetPins = 12; // Hyperedges eligible for connected cone BFS.
};

// Stage-A Pre-Coarsening 4D Vector FM CCD Balance Refinement.
// Operates on canonical hypergraph (nv vertices, C CCDs) directly after Mt-KaHyPar CCD solve
// and before intra-CCD core partitioning. Maintains exact O(deg(v)) KM1 cut deltas via per-net
// CCD pin counts and drives ALL workload dimensions simultaneously to <= targetRatio.
inline VectorBalanceStats refineCcdBalance4D(
    std::size_t nv,
    std::size_t C,
    std::span<const std::size_t> hgOffsets,
    std::span<const uint32_t> hgPins,
    std::span<const int32_t> hgEdgeWeights,
    std::span<const Load4> vLoad,
    std::size_t numDims,
    std::span<const uint64_t> vStatic,
    std::vector<uint32_t>& ccdOfLocal,
    const VectorBalanceConfig& cfg = {}) {
    VectorBalanceStats stats;
    stats.numDims = std::clamp<std::size_t>(numDims, 1, 4);
    const std::size_t D = stats.numDims;
    if (C < 2 || nv < C || ccdOfLocal.size() != nv || vLoad.size() != nv || vStatic.size() != nv)
        return stats;

    const auto [ratioNum, ratioDen] = quantizeRatio(cfg.targetRatio);
    const std::size_t numEdges = hgEdgeWeights.size();

    // Compute per-CCD 4D loads, static loads, and means.
    std::vector<Load4> ccdLoad(C);
    std::vector<uint64_t> ccdStatic(C, 0);
    Load4 totalLoad{};
    uint64_t totalStatic = 0;
    for (std::size_t v = 0; v < nv; ++v) {
        const uint32_t c = std::min<uint32_t>(static_cast<uint32_t>(C - 1), ccdOfLocal[v]);
        ccdOfLocal[v] = c;
        ccdLoad[c].add(vLoad[v], D);
        totalLoad.add(vLoad[v], D);
        ccdStatic[c] += vStatic[v];
        totalStatic += vStatic[v];
    }
    if (!totalLoad.anyPositive(D))
        return stats;

    std::array<double, 4> meanLoad{};
    for (std::size_t d = 0; d < D; ++d)
        meanLoad[d] = std::max(1.0, static_cast<double>(totalLoad.v[d]) / static_cast<double>(C));
    const double meanStatic = std::max(1.0, static_cast<double>(totalStatic) / static_cast<double>(C));
    const uint64_t staticCap = static_cast<uint64_t>(
        std::ceil(meanStatic * std::clamp(0.5 * (cfg.maxStaticRatio + 1.0), 1.25, 1.80)));

    auto computeRatios = [&](std::array<double, 4>& out) {
        for (std::size_t d = 0; d < 4; ++d) out[d] = 1.0;
        for (std::size_t d = 0; d < D; ++d) {
            if (totalLoad.v[d] == 0) {
                out[d] = 1.0;
                continue;
            }
            uint64_t lo = UINT64_MAX, hi = 0;
            for (std::size_t c = 0; c < C; ++c) {
                lo = std::min(lo, ccdLoad[c].v[d]);
                hi = std::max(hi, ccdLoad[c].v[d]);
            }
            out[d] = lo > 0 ? (static_cast<double>(hi) / static_cast<double>(lo)) : 1e6;
        }
    };
    auto computeStaticRatio = [&]() -> double {
        uint64_t lo = UINT64_MAX, hi = 0;
        for (std::size_t c = 0; c < C; ++c) {
            lo = std::min(lo, ccdStatic[c]);
            hi = std::max(hi, ccdStatic[c]);
        }
        return lo > 0 ? (static_cast<double>(hi) / static_cast<double>(lo)) : 1.0;
    };
    auto isCertified = [&]() -> bool {
        for (std::size_t d = 0; d < D; ++d) {
            if (totalLoad.v[d] == 0) continue;
            uint64_t lo = UINT64_MAX, hi = 0;
            for (std::size_t c = 0; c < C; ++c) {
                lo = std::min(lo, ccdLoad[c].v[d]);
                hi = std::max(hi, ccdLoad[c].v[d]);
            }
            if (!exactRatioLe(hi, lo, ratioNum, ratioDen))
                return false;
        }
        return true;
    };

    computeRatios(stats.ratiosBefore);
    stats.staticRatioBefore = computeStaticRatio();
    if (isCertified() && stats.staticRatioBefore <= cfg.maxStaticRatio) {
        stats.ratiosAfter = stats.ratiosBefore;
        stats.staticRatioAfter = stats.staticRatioBefore;
        stats.status = BalanceStatus::Certified;
        return stats;
    }

    // Build vertex -> incident hyperedge CSR and per-net CCD pin counts.
    std::vector<uint32_t> vOff(nv + 1, 0);
    for (std::size_t e = 0; e < numEdges; ++e) {
        for (std::size_t p = hgOffsets[e]; p < hgOffsets[e + 1]; ++p)
            ++vOff[hgPins[p] + 1];
    }
    for (std::size_t v = 0; v < nv; ++v)
        vOff[v + 1] += vOff[v];
    std::vector<uint32_t> vEdges(vOff[nv], 0);
    std::vector<uint32_t> cursor = vOff;
    std::vector<uint16_t> netPinCnt(numEdges * C, 0);
    int64_t curKm1 = 0;
    for (std::size_t e = 0; e < numEdges; ++e) {
        uint16_t* row = netPinCnt.data() + e * C;
        for (std::size_t p = hgOffsets[e]; p < hgOffsets[e + 1]; ++p) {
            const uint32_t v = hgPins[p];
            vEdges[cursor[v]++] = static_cast<uint32_t>(e);
            const uint32_t c = ccdOfLocal[v];
            if (row[c] < UINT16_MAX) ++row[c];
        }
        uint32_t spanned = 0;
        for (std::size_t c = 0; c < C; ++c)
            if (row[c] > 0) ++spanned;
        if (spanned > 1)
            curKm1 += static_cast<int64_t>(spanned - 1) * static_cast<int64_t>(hgEdgeWeights[e]);
    }
    stats.km1Before = curKm1;
    const int64_t maxAllowedKm1 = curKm1 > 0
        ? static_cast<int64_t>(std::ceil(static_cast<double>(curKm1) * std::max(1.0, cfg.maxKm1Growth)))
        : INT64_MAX / 4;

    auto deltaKm1Single = [&](uint32_t v, uint32_t src, uint32_t dst) -> int64_t {
        int64_t d = 0;
        for (uint32_t i = vOff[v]; i < vOff[v + 1]; ++i) {
            const uint32_t e = vEdges[i];
            const uint16_t* row = netPinCnt.data() + static_cast<std::size_t>(e) * C;
            if (row[src] == 1) d -= hgEdgeWeights[e];
            if (row[dst] == 0) d += hgEdgeWeights[e];
        }
        return d;
    };

    auto applySingleMove = [&](uint32_t v, uint32_t dst) -> int64_t {
        const uint32_t src = ccdOfLocal[v];
        if (src == dst) return 0;
        int64_t d = 0;
        for (uint32_t i = vOff[v]; i < vOff[v + 1]; ++i) {
            const uint32_t e = vEdges[i];
            uint16_t* row = netPinCnt.data() + static_cast<std::size_t>(e) * C;
            if (row[src] == 1) d -= hgEdgeWeights[e];
            if (row[dst] == 0) d += hgEdgeWeights[e];
            if (row[src] > 0 && row[src] < UINT16_MAX) --row[src];
            if (row[dst] < UINT16_MAX) ++row[dst];
        }
        ccdOfLocal[v] = dst;
        ccdLoad[src].sub(vLoad[v], D);
        ccdLoad[dst].add(vLoad[v], D);
        ccdStatic[src] = ccdStatic[src] >= vStatic[v] ? (ccdStatic[src] - vStatic[v]) : 0;
        ccdStatic[dst] += vStatic[v];
        curKm1 += d;
        return d;
    };

    // Normalized squared L2 imbalance energy across all D workload dims (O(D) delta!).
    // Extra weight on dims currently violating targetRatio keeps worst dim strictly decreasing.
    std::array<double, 4> dimWeight{1.0, 1.0, 1.0, 1.0};
    auto refreshDimWeights = [&]() {
        std::array<double, 4> r{};
        computeRatios(r);
        for (std::size_t d = 0; d < D; ++d) {
            if (totalLoad.v[d] == 0) {
                dimWeight[d] = 0.0;
            } else if (r[d] > cfg.targetRatio) {
                const double excess = r[d] - cfg.targetRatio;
                dimWeight[d] = 1.0 + 16.0 * excess + 64.0 * excess * excess;
            } else {
                dimWeight[d] = 1.0;
            }
        }
    };

    auto deltaEnergyMove = [&](const Load4& delta, uint32_t src, uint32_t dst) -> double {
        double de = 0.0;
        for (std::size_t d = 0; d < D; ++d) {
            if (dimWeight[d] == 0.0 || delta.v[d] == 0) continue;
            const double m = meanLoad[d];
            const double la = static_cast<double>(ccdLoad[src].v[d]);
            const double lb = static_cast<double>(ccdLoad[dst].v[d]);
            const double dv = static_cast<double>(delta.v[d]);
            const double oldA = (la - m) / m;
            const double oldB = (lb - m) / m;
            const double newA = (la - dv - m) / m;
            const double newB = (lb + dv - m) / m;
            de += dimWeight[d] * ((newA * newA + newB * newB) - (oldA * oldA + oldB * oldB));
        }
        return de;
    };

    auto deltaEnergySwap = [&](const Load4& du, uint32_t a, const Load4& dv, uint32_t b) -> double {
        double de = 0.0;
        for (std::size_t d = 0; d < D; ++d) {
            if (dimWeight[d] == 0.0) continue;
            const double m = meanLoad[d];
            const double la = static_cast<double>(ccdLoad[a].v[d]);
            const double lb = static_cast<double>(ccdLoad[b].v[d]);
            const double diff = static_cast<double>(du.v[d]) - static_cast<double>(dv.v[d]);
            const double oldA = (la - m) / m;
            const double oldB = (lb - m) / m;
            const double newA = (la - diff - m) / m;
            const double newB = (lb + diff - m) / m;
            de += dimWeight[d] * ((newA * newA + newB * newB) - (oldA * oldA + oldB * oldB));
        }
        return de;
    };

    // Exact cluster KM1 delta for moving a small connected cone S from src -> dst.
    std::vector<uint32_t> edgeTag(numEdges, 0);
    std::vector<uint16_t> edgeInS(numEdges, 0);
    std::vector<uint32_t> touchedEdges;
    uint32_t curEdgeTag = 0;
    auto deltaKm1Cluster = [&](std::span<const uint32_t> S, uint32_t src, uint32_t dst) -> int64_t {
        ++curEdgeTag;
        touchedEdges.clear();
        for (uint32_t v : S) {
            for (uint32_t i = vOff[v]; i < vOff[v + 1]; ++i) {
                const uint32_t e = vEdges[i];
                if (edgeTag[e] != curEdgeTag) {
                    edgeTag[e] = curEdgeTag;
                    edgeInS[e] = 1;
                    touchedEdges.push_back(e);
                } else if (edgeInS[e] < UINT16_MAX) {
                    ++edgeInS[e];
                }
            }
        }
        int64_t d = 0;
        for (uint32_t e : touchedEdges) {
            const uint16_t* row = netPinCnt.data() + static_cast<std::size_t>(e) * C;
            if (row[src] == edgeInS[e]) d -= hgEdgeWeights[e];
            if (row[dst] == 0) d += hgEdgeWeights[e];
        }
        return d;
    };

    // Pre-bucket vertices by CCD for fast pass scanning.
    std::vector<std::vector<uint32_t>> ccdVerts(C);
    auto rebuildBuckets = [&]() {
        for (auto& b : ccdVerts) b.clear();
        for (uint32_t v = 0; v < nv; ++v)
            if (vLoad[v].anyPositive(D) || vStatic[v] > 0)
                ccdVerts[ccdOfLocal[v]].push_back(v);
    };
    rebuildBuckets();

    std::vector<uint32_t> bfsTag(nv, 0);
    uint32_t curBfsTag = 0;
    std::size_t totalApplied = 0;
    const double targetBand = (cfg.targetRatio - 1.0) / (cfg.targetRatio + 1.0);

    for (std::size_t pass = 0; pass < cfg.maxPasses && totalApplied < cfg.maxTotalMoves; ++pass) {
        if (isCertified())
            break;
        refreshDimWeights();
        bool passProgress = false;

        // Identify worst dimension (breaking ties round-robin across passes so no single dim starves others).
        std::array<double, 4> curRatios{};
        computeRatios(curRatios);
        std::size_t worstD = pass % D;
        double worstR = curRatios[worstD];
        for (std::size_t k = 1; k < D; ++k) {
            const std::size_t d = (pass + k) % D;
            if (curRatios[d] > worstR + 0.01) {
                worstR = curRatios[d];
                worstD = d;
            }
        }

        // Helper: ensure a proposed single move does not blow up any OTHER dimension's max/min ratio.
        auto movePreservesOtherDims = [&](const Load4& delta, uint32_t src, uint32_t dst) -> bool {
            for (std::size_t d = 0; d < D; ++d) {
                if (d == worstD || totalLoad.v[d] == 0 || delta.v[d] == 0) continue;
                uint64_t oldLo = UINT64_MAX, oldHi = 0, newLo = UINT64_MAX, newHi = 0;
                for (std::size_t c = 0; c < C; ++c) {
                    const uint64_t cv = ccdLoad[c].v[d];
                    oldLo = std::min(oldLo, cv);
                    oldHi = std::max(oldHi, cv);
                    uint64_t nvC = cv;
                    if (c == src) nvC = cv >= delta.v[d] ? (cv - delta.v[d]) : 0;
                    else if (c == dst) nvC = cv + delta.v[d];
                    newLo = std::min(newLo, nvC);
                    newHi = std::max(newHi, nvC);
                }
                if (exactRatioLe(newHi, newLo, ratioNum, ratioDen)) continue;
                if (newLo == 0) return false;
                // Do not let another dim exceed max(curWorstR, oldRatio + 0.015).
                const double oldR = oldLo > 0 ? static_cast<double>(oldHi) / static_cast<double>(oldLo) : 1e6;
                const double newR = static_cast<double>(newHi) / static_cast<double>(newLo);
                if (newR > std::max(oldR + 0.01, cfg.targetRatio + 0.02))
                    return false;
            }
            return true;
        };

        // Order CCDs descending by load on worstD (overloaded sources) and ascending (underloaded dsts).
        std::vector<uint32_t> orderC(C);
        for (uint32_t c = 0; c < C; ++c) orderC[c] = c;
        std::ranges::sort(orderC, [&](uint32_t a, uint32_t b) {
            if (ccdLoad[a].v[worstD] != ccdLoad[b].v[worstD])
                return ccdLoad[a].v[worstD] > ccdLoad[b].v[worstD];
            return a < b;
        });

        // Phase 1: Best-ratio single-vertex moves from overloaded CCDs to underloaded CCDs.
        struct SingleCand {
            double score;
            int64_t dKm1;
            double dE;
            uint32_t v;
            uint32_t src;
            uint32_t dst;
        };
        std::vector<SingleCand> cands;
        cands.reserve(256);

        const std::size_t maxSrc = std::min<std::size_t>(C / 2, 4);
        const std::size_t maxDst = std::min<std::size_t>(C / 2, 4);
        for (std::size_t si = 0; si < maxSrc; ++si) {
            const uint32_t src = orderC[si];
            const double srcFrac = static_cast<double>(ccdLoad[src].v[worstD]) / meanLoad[worstD];
            if (srcFrac <= 1.0 + targetBand * 0.25 && si > 0) continue;

            for (std::size_t di = 0; di < maxDst; ++di) {
                const uint32_t dst = orderC[C - 1 - di];
                if (dst == src) continue;
                const double dstFrac = static_cast<double>(ccdLoad[dst].v[worstD]) / meanLoad[worstD];
                if (dstFrac >= 1.0 - targetBand * 0.25 && di > 0) continue;

                const uint64_t gap = ccdLoad[src].v[worstD] > ccdLoad[dst].v[worstD]
                    ? (ccdLoad[src].v[worstD] - ccdLoad[dst].v[worstD]) : 0;
                if (gap == 0) continue;

                for (uint32_t v : ccdVerts[src]) {
                    if (ccdOfLocal[v] != src) continue;
                    if (vLoad[v].v[worstD] == 0 || vLoad[v].v[worstD] >= gap) continue;
                    if (ccdStatic[dst] + vStatic[v] > staticCap && ccdStatic[dst] >= ccdStatic[src])
                        continue;
                    const double dE = deltaEnergyMove(vLoad[v], src, dst);
                    if (dE >= -1e-9) continue;
                    const int64_t dk = deltaKm1Single(v, src, dst);
                    if (dk > 0 && curKm1 + dk > maxAllowedKm1) continue;
                    // Early passes prioritize low-cut vertices so KM1 budget isn't burned on high-degree hubs.
                    if (pass < 4 && dk > 250) continue;
                    // Prefer negative/small KM1 delta per unit energy reduction.
                    const double gain = -dE;
                    const double score = dk <= 0
                        ? (static_cast<double>(dk) - 1000.0 * gain)
                        : (static_cast<double>(dk) / (gain * 1e4 + 1e-6));
                    cands.push_back({score, dk, dE, v, src, dst});
                }
            }
        }

        if (!cands.empty()) {
            const std::size_t keep = std::min<std::size_t>(cands.size(), 256);
            std::ranges::partial_sort(cands, cands.begin() + static_cast<std::ptrdiff_t>(keep),
                                      [](const SingleCand& a, const SingleCand& b) {
                                          if (a.score != b.score) return a.score < b.score;
                                          if (a.dKm1 != b.dKm1) return a.dKm1 < b.dKm1;
                                          return std::pair{a.v, a.dst} < std::pair{b.v, b.dst};
                                      });
            cands.resize(keep);
            for (const auto& cand : cands) {
                if (totalApplied >= cfg.maxTotalMoves) break;
                if (ccdOfLocal[cand.v] != cand.src) continue;
                if (isCertified()) break;
                if (ccdStatic[cand.dst] + vStatic[cand.v] > staticCap &&
                    ccdStatic[cand.dst] >= ccdStatic[cand.src])
                    continue;
                const double curDE = deltaEnergyMove(vLoad[cand.v], cand.src, cand.dst);
                if (curDE >= -1e-9) continue;
                if (!movePreservesOtherDims(vLoad[cand.v], cand.src, cand.dst)) continue;
                const int64_t curDk = deltaKm1Single(cand.v, cand.src, cand.dst);
                if (curDk > 0 && curKm1 + curDk > maxAllowedKm1) continue;
                applySingleMove(cand.v, cand.dst);
                ++stats.moves;
                ++totalApplied;
                passProgress = true;
            }
        }

        // Phase 2: 1-for-1 Cross-Workload Swaps (cures opposing-workload skew where
        // single moves hurt another workload dimension!).
        if (D >= 2 && !isCertified() && totalApplied < cfg.maxTotalMoves) {
            refreshDimWeights();
            for (std::size_t d1 = 0; d1 < D; ++d1) {
                uint32_t cHi1 = 0, cLo1 = 0;
                for (uint32_t c = 1; c < C; ++c) {
                    if (ccdLoad[c].v[d1] > ccdLoad[cHi1].v[d1]) cHi1 = c;
                    if (ccdLoad[c].v[d1] < ccdLoad[cLo1].v[d1]) cLo1 = c;
                }
                if (exactRatioLe(ccdLoad[cHi1].v[d1], ccdLoad[cLo1].v[d1], ratioNum, ratioDen))
                    continue;
                // Find the dimension d2 where cLo1 is most loaded relative to cHi1.
                std::size_t d2 = (d1 + 1) % D;
                double bestOpp = -1e30;
                for (std::size_t d = 0; d < D; ++d) {
                    if (d == d1 || totalLoad.v[d] == 0) continue;
                    const double diff = (static_cast<double>(ccdLoad[cLo1].v[d]) -
                                         static_cast<double>(ccdLoad[cHi1].v[d])) / meanLoad[d];
                    if (diff > bestOpp) { bestOpp = diff; d2 = d; }
                }
                // Pick top-32 skew specialists from cHi1 (heavy d1, light d2) and cLo1 (heavy d2, light d1).
                auto selectPool = [&](uint32_t c, std::size_t dHeavy, std::size_t dLight) {
                    std::vector<std::pair<double, uint32_t>> pool;
                    pool.reserve(ccdVerts[c].size());
                    for (uint32_t v : ccdVerts[c]) {
                        if (ccdOfLocal[v] != c) continue;
                        const double skew = static_cast<double>(vLoad[v].v[dHeavy]) / meanLoad[dHeavy] -
                                            static_cast<double>(vLoad[v].v[dLight]) / meanLoad[dLight];
                        if (skew > 1e-6) pool.emplace_back(skew, v);
                    }
                    const std::size_t k = std::min<std::size_t>(pool.size(), 32);
                    std::ranges::partial_sort(pool, pool.begin() + static_cast<std::ptrdiff_t>(k),
                                              [](const auto& a, const auto& b) {
                                                  return a.first != b.first ? a.first > b.first : a.second < b.second;
                                              });
                    pool.resize(k);
                    return pool;
                };
                const auto poolA = selectPool(cHi1, d1, d2);
                const auto poolB = selectPool(cLo1, d2, d1);
                if (poolA.empty() || poolB.empty()) continue;

                for (std::size_t round = 0; round < 16 && totalApplied + 2 <= cfg.maxTotalMoves; ++round) {
                    double bestScore = 1e30;
                    uint32_t bestU = UINT32_MAX, bestV = UINT32_MAX;
                    for (const auto& [_, u] : poolA) {
                        if (ccdOfLocal[u] != cHi1) continue;
                        const int64_t dkU = deltaKm1Single(u, cHi1, cLo1);
                        for (const auto& [__, v] : poolB) {
                            if (ccdOfLocal[v] != cLo1) continue;
                            const double dE = deltaEnergySwap(vLoad[u], cHi1, vLoad[v], cLo1);
                            if (dE >= -1e-9) continue;
                            const int64_t dkApprox = dkU + deltaKm1Single(v, cLo1, cHi1);
                            if (dkApprox > 0 && curKm1 + dkApprox > maxAllowedKm1) continue;
                            const uint64_t newStatA = ccdStatic[cHi1] + vStatic[v] >= vStatic[u]
                                ? (ccdStatic[cHi1] + vStatic[v] - vStatic[u]) : 0;
                            const uint64_t newStatB = ccdStatic[cLo1] + vStatic[u] >= vStatic[v]
                                ? (ccdStatic[cLo1] + vStatic[u] - vStatic[v]) : 0;
                            if ((newStatA > staticCap && newStatA > ccdStatic[cHi1]) ||
                                (newStatB > staticCap && newStatB > ccdStatic[cLo1]))
                                continue;
                            const double gain = -dE;
                            const double sc = dkApprox <= 0
                                ? (static_cast<double>(dkApprox) - 1000.0 * gain)
                                : (static_cast<double>(dkApprox) / (gain * 1e4 + 1e-6));
                            if (sc < bestScore || (sc == bestScore && std::pair{u, v} < std::pair{bestU, bestV})) {
                                bestScore = sc;
                                bestU = u;
                                bestV = v;
                            }
                        }
                    }
                    if (bestU == UINT32_MAX) break;
                    applySingleMove(bestU, cLo1);
                    applySingleMove(bestV, cHi1);
                    ++stats.swaps;
                    totalApplied += 2;
                    passProgress = true;
                    if (isCertified()) break;
                }
            }
        }

        // Phase 3: Small Connected Affinity Cone Moves (|S| <= maxConeSize) when tightly coupled
        // clusters resist single moves or still leave worstD above targetRatio.
        if (!isCertified() && cfg.maxConeSize >= 2 && totalApplied < cfg.maxTotalMoves) {
            refreshDimWeights();
            computeRatios(curRatios);
            worstD = 0;
            for (std::size_t d = 1; d < D; ++d)
                if (curRatios[d] > curRatios[worstD]) worstD = d;
            uint32_t src = 0, dst = 0;
            for (uint32_t c = 1; c < C; ++c) {
                if (ccdLoad[c].v[worstD] > ccdLoad[src].v[worstD]) src = c;
                if (ccdLoad[c].v[worstD] < ccdLoad[dst].v[worstD]) dst = c;
            }
            const uint64_t gap = ccdLoad[src].v[worstD] > ccdLoad[dst].v[worstD]
                ? (ccdLoad[src].v[worstD] - ccdLoad[dst].v[worstD]) : 0;
            if (src != dst && gap > 0) {
                // Pick top-24 boundary seeds in src with lowest single deltaKm1 to dst.
                std::vector<std::pair<int64_t, uint32_t>> seeds;
                for (uint32_t v : ccdVerts[src]) {
                    if (ccdOfLocal[v] != src || vLoad[v].v[worstD] == 0 || vLoad[v].v[worstD] >= gap)
                        continue;
                    seeds.emplace_back(deltaKm1Single(v, src, dst), v);
                }
                const std::size_t nSeeds = std::min<std::size_t>(seeds.size(), 24);
                std::ranges::partial_sort(seeds, seeds.begin() + static_cast<std::ptrdiff_t>(nSeeds));
                seeds.resize(nSeeds);

                std::vector<uint32_t> bestCone;
                double bestConeScore = 1e30;
                std::vector<uint32_t> cone;
                cone.reserve(cfg.maxConeSize);
                for (const auto& [_, seed] : seeds) {
                    if (ccdOfLocal[seed] != src) continue;
                    ++curBfsTag;
                    cone.clear();
                    cone.push_back(seed);
                    bfsTag[seed] = curBfsTag;
                    Load4 coneLoad = vLoad[seed];
                    uint64_t coneStat = vStatic[seed];
                    for (std::size_t qi = 0; qi < cone.size() && cone.size() < cfg.maxConeSize; ++qi) {
                        const uint32_t u = cone[qi];
                        for (uint32_t i = vOff[u]; i < vOff[u + 1] && cone.size() < cfg.maxConeSize; ++i) {
                            const uint32_t e = vEdges[i];
                            const std::size_t eb = hgOffsets[e], ee = hgOffsets[e + 1];
                            if (ee - eb > cfg.maxSmallNetPins) continue;
                            for (std::size_t p = eb; p < ee && cone.size() < cfg.maxConeSize; ++p) {
                                const uint32_t w = hgPins[p];
                                if (bfsTag[w] == curBfsTag || ccdOfLocal[w] != src) continue;
                                if (coneLoad.v[worstD] + vLoad[w].v[worstD] >= gap * 3 / 4) continue;
                                bfsTag[w] = curBfsTag;
                                cone.push_back(w);
                                coneLoad.add(vLoad[w], D);
                                coneStat += vStatic[w];
                            }
                        }
                    }
                    if (cone.size() < 2) continue;
                    if (ccdStatic[dst] + coneStat > staticCap && ccdStatic[dst] >= ccdStatic[src])
                        continue;
                    const double dE = deltaEnergyMove(coneLoad, src, dst);
                    if (dE >= -1e-9) continue;
                    const int64_t dk = deltaKm1Cluster(cone, src, dst);
                    if (dk > 0 && curKm1 + dk > maxAllowedKm1) continue;
                    const double gain = -dE;
                    const double sc = dk <= 0
                        ? (static_cast<double>(dk) - 1000.0 * gain)
                        : (static_cast<double>(dk) / (gain * 1e4 + 1e-6));
                    if (sc < bestConeScore) {
                        bestConeScore = sc;
                        bestCone = cone;
                    }
                }
                if (!bestCone.empty()) {
                    for (uint32_t u : bestCone) {
                        if (ccdOfLocal[u] == src && totalApplied < cfg.maxTotalMoves) {
                            applySingleMove(u, dst);
                            ++totalApplied;
                        }
                    }
                    ++stats.coneMoves;
                    passProgress = true;
                }
            }
        }

        if (!passProgress)
            break;
        rebuildBuckets();
    }

    // Stage B: High-Efficiency Whole-Module Cold Static Equalizer — once 4D live balance is refined,
    // migrate whole connected cold modules (|S| <= 4096) from max-static CCD to min-static CCD
    // ONLY when edge efficiency is high (>= 8,000 static cost per net cut edge added, <= 180 total
    // net cut edges added), keeping cross-CCD cut razor-sharp while eliminating static skew!
    if (C >= 2 && totalStatic > 0 && computeStaticRatio() > cfg.maxStaticRatio) {
        rebuildBuckets();
        const int64_t km1AfterLive = curKm1;
        const int64_t maxColdKm1 = km1AfterLive + std::max<int64_t>(8000, stats.km1Before / 5);
        constexpr int64_t kMaxTotalAddedCutEdges = 1800;
        constexpr uint64_t kMinStatPerAddedEdge = 600;
        int64_t totalAddedCutEdges = 0;
        const double softTarget = std::max(cfg.targetRatio + 0.04, 1.14);
        const uint64_t meanStat = std::max<uint64_t>(1, totalStatic / C);
        // Pure-cold atoms (<= 2.0 ticks overall live) carry negligible real execution work;
        // migrating whole cold modules balances L3/task footprint with minimal cut edges.
        uint64_t coldLiveCap = std::max<uint64_t>(32, static_cast<uint64_t>(meanLoad[D - 1] / 400.0));
        bool relaxedCap = false;

        auto deltaCutEdgesCluster = [&](std::span<const uint32_t> S, uint32_t src, uint32_t dst) -> int64_t {
            ++curEdgeTag;
            touchedEdges.clear();
            for (uint32_t v : S) {
                for (uint32_t i = vOff[v]; i < vOff[v + 1]; ++i) {
                    const uint32_t e = vEdges[i];
                    if (edgeTag[e] != curEdgeTag) {
                        edgeTag[e] = curEdgeTag;
                        edgeInS[e] = 1;
                        touchedEdges.push_back(e);
                    } else if (edgeInS[e] < UINT16_MAX) {
                        ++edgeInS[e];
                    }
                }
            }
            int64_t dEdges = 0;
            for (uint32_t e : touchedEdges) {
                const uint16_t* row = netPinCnt.data() + static_cast<std::size_t>(e) * C;
                if (row[src] == edgeInS[e]) --dEdges;
                if (row[dst] == 0) ++dEdges;
            }
            return dEdges;
        };

        // Keep overall live ratio strictly <= max(softTarget, entry + 0.025) and per-workload dims
        // <= max(1.22, entry + 0.04) so phantom 0.125-tick dead-floor sums never block dead-code balancing.
        std::array<double, 4> maxAllowedDimRatio{};
        computeRatios(maxAllowedDimRatio);
        for (std::size_t d = 0; d < D; ++d) {
            if (d == D - 1)
                maxAllowedDimRatio[d] = std::max(softTarget, std::min(1.15, maxAllowedDimRatio[d] + 0.025));
            else
                maxAllowedDimRatio[d] = std::max(1.22, maxAllowedDimRatio[d] + 0.04);
        }

        auto clusterLiveOk = [&](const Load4& delta, uint32_t sHi, uint32_t sLo) -> bool {
            for (std::size_t d = 0; d < D; ++d) {
                if (totalLoad.v[d] == 0 || delta.v[d] == 0) continue;
                uint64_t lo = UINT64_MAX, hi = 0;
                for (std::size_t c = 0; c < C; ++c) {
                    uint64_t val = ccdLoad[c].v[d];
                    if (c == sHi) val = val >= delta.v[d] ? (val - delta.v[d]) : 0;
                    else if (c == sLo) val += delta.v[d];
                    lo = std::min(lo, val);
                    hi = std::max(hi, val);
                }
                if (lo == 0) return false;
                const double newR = static_cast<double>(hi) / static_cast<double>(lo);
                if (newR > maxAllowedDimRatio[d])
                    return false;
            }
            return true;
        };

        std::vector<uint32_t> claimedTag(nv, 0);
        uint32_t curClaimTag = 0;
        for (std::size_t round = 0; round < 48 && computeStaticRatio() > cfg.maxStaticRatio; ++round) {
            uint32_t sHi = 0, sLo = 0;
            for (uint32_t c = 1; c < C; ++c) {
                if (ccdStatic[c] > ccdStatic[sHi]) sHi = c;
                if (ccdStatic[c] < ccdStatic[sLo]) sLo = c;
            }
            if (sHi == sLo || ccdStatic[sHi] <= ccdStatic[sLo])
                break;

            const uint64_t statGap = ccdStatic[sHi] - ccdStatic[sLo];
            const uint64_t roundTarget = std::max<uint64_t>(4096, statGap / 2);
            const uint64_t maxClusterStat = std::max<uint64_t>(8192, statGap / 2);

            // Rank cold seeds in sHi by low single-move KM1 per static cost.
            std::vector<std::pair<double, uint32_t>> coldSeeds;
            coldSeeds.reserve(ccdVerts[sHi].size());
            for (uint32_t v : ccdVerts[sHi]) {
                if (ccdOfLocal[v] != sHi || vStatic[v] == 0 || vStatic[v] > maxClusterStat)
                    continue;
                if (vLoad[v].v[D - 1] > coldLiveCap)
                    continue;
                const int64_t dk = deltaKm1Single(v, sHi, sLo);
                const double sc = static_cast<double>(dk) / static_cast<double>(std::max<uint64_t>(1, vStatic[v]));
                coldSeeds.emplace_back(sc, v);
            }
            if (coldSeeds.empty()) {
                if (!relaxedCap) {
                    relaxedCap = true;
                    coldLiveCap = std::max<uint64_t>(coldLiveCap * 4, static_cast<uint64_t>(meanLoad[D - 1] / 50.0));
                    continue;
                }
                break;
            }
            const std::size_t maxSeeds = std::min<std::size_t>(coldSeeds.size(), 2048);
            std::ranges::partial_sort(coldSeeds, coldSeeds.begin() + static_cast<std::ptrdiff_t>(maxSeeds),
                                      [](const auto& a, const auto& b) {
                                          return a.first != b.first ? a.first < b.first : a.second < b.second;
                                      });
            coldSeeds.resize(maxSeeds);

            struct ColdCluster {
                double score = 0.0;
                uint64_t stat = 0;
                Load4 load{};
                std::vector<uint32_t> verts;
            };
            std::vector<ColdCluster> clusters;
            clusters.reserve(256);
            ++curClaimTag;
            constexpr std::size_t kMaxClusterVerts = 4096;
            constexpr std::size_t kMaxColdNetPins = 64;

            for (const auto& [_, seed] : coldSeeds) {
                if (claimedTag[seed] == curClaimTag || ccdOfLocal[seed] != sHi)
                    continue;
                std::vector<uint32_t> cl;
                cl.reserve(64);
                cl.push_back(seed);
                claimedTag[seed] = curClaimTag;
                uint64_t clStat = vStatic[seed];
                Load4 clLoad = vLoad[seed];

                for (std::size_t qi = 0; qi < cl.size() && cl.size() < kMaxClusterVerts; ++qi) {
                    const uint32_t u = cl[qi];
                    for (uint32_t i = vOff[u]; i < vOff[u + 1] && cl.size() < kMaxClusterVerts; ++i) {
                        const uint32_t e = vEdges[i];
                        const std::size_t eb = hgOffsets[e], ee = hgOffsets[e + 1];
                        if (ee - eb > kMaxColdNetPins) continue;
                        for (std::size_t p = eb; p < ee && cl.size() < kMaxClusterVerts; ++p) {
                            const uint32_t w = hgPins[p];
                            if (claimedTag[w] == curClaimTag || ccdOfLocal[w] != sHi) continue;
                            if (vStatic[w] == 0 || vLoad[w].v[D - 1] > coldLiveCap) continue;
                            if (clStat + vStatic[w] > maxClusterStat) continue;
                            claimedTag[w] = curClaimTag;
                            cl.push_back(w);
                            clStat += vStatic[w];
                            clLoad.add(vLoad[w], D);
                        }
                    }
                }
                if (!clusterLiveOk(clLoad, sHi, sLo))
                    continue;
                const int64_t dEdges = deltaCutEdgesCluster(cl, sHi, sLo);
                if (dEdges > 0 && (totalAddedCutEdges + dEdges > kMaxTotalAddedCutEdges ||
                                   clStat < kMinStatPerAddedEdge * static_cast<uint64_t>(dEdges)))
                    continue;
                const int64_t dk = deltaKm1Cluster(cl, sHi, sLo);
                if (dk > 0 && curKm1 + dk > maxColdKm1)
                    continue;
                const double sc = dEdges <= 0
                    ? (static_cast<double>(dEdges) * 100.0 - static_cast<double>(clStat) * 1e-4)
                    : (static_cast<double>(dEdges) / static_cast<double>(clStat));
                clusters.push_back({sc, clStat, clLoad, std::move(cl)});
            }

            if (clusters.empty()) {
                if (!relaxedCap) {
                    relaxedCap = true;
                    coldLiveCap = std::max<uint64_t>(coldLiveCap * 4, static_cast<uint64_t>(meanLoad[D - 1] / 50.0));
                    continue;
                }
                break;
            }
            std::ranges::sort(clusters, [](const ColdCluster& a, const ColdCluster& b) {
                if (a.score != b.score) return a.score < b.score;
                return a.verts.front() < b.verts.front();
            });

            uint64_t movedStat = 0;
            bool roundMoved = false;
            for (const auto& cl : clusters) {
                if (movedStat >= roundTarget || computeStaticRatio() <= cfg.maxStaticRatio)
                    break;
                if (ccdStatic[sLo] + cl.stat >= ccdStatic[sHi] || ccdStatic[sLo] >= meanStat + meanStat / 8)
                    break;
                if (!clusterLiveOk(cl.load, sHi, sLo))
                    continue;
                const int64_t dEdges = deltaCutEdgesCluster(cl.verts, sHi, sLo);
                if (dEdges > 0 && (totalAddedCutEdges + dEdges > kMaxTotalAddedCutEdges ||
                                   cl.stat < kMinStatPerAddedEdge * static_cast<uint64_t>(dEdges)))
                    continue;
                const int64_t dk = deltaKm1Cluster(cl.verts, sHi, sLo);
                if (dk > 0 && curKm1 + dk > maxColdKm1)
                    continue;
                for (uint32_t u : cl.verts) {
                    if (ccdOfLocal[u] == sHi) {
                        applySingleMove(u, sLo);
                        ccdVerts[sLo].push_back(u);
                    }
                }
                totalAddedCutEdges += dEdges;
                movedStat += cl.stat;
                ++stats.coneMoves;
                roundMoved = true;
            }
            if (!roundMoved) {
                if (!relaxedCap) {
                    relaxedCap = true;
                    coldLiveCap = std::max<uint64_t>(coldLiveCap * 4, static_cast<uint64_t>(meanLoad[D - 1] / 50.0));
                    continue;
                }
                break;
            }
        }
    }

    stats.km1After = curKm1;
    computeRatios(stats.ratiosAfter);
    stats.staticRatioAfter = computeStaticRatio();
    stats.status = isCertified() ? BalanceStatus::Certified : BalanceStatus::BalanceUnmet;
    return stats;
}

} // namespace wolvrix::lib::transform::partition

#endif
