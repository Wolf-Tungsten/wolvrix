#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_OUTER_REPCUT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_OUTER_REPCUT_HPP

#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/hot-classification.hpp"
#include "transform/grhsim-guide/model.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/mtask.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/grhsim-partition/scenario-balance.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <numeric>
#include <queue>
#include <ranges>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::partition {

struct OuterRepCutReader {
    core::OperationId operation;
    std::size_t operand = 0;
};

struct OuterRepCutSplit {
    std::vector<core::OperationId> cone;
    std::vector<OuterRepCutReader> readers;
    bool isScalarRead = false;
};

struct OuterRepCutStats {
    bool ran = false;
    std::size_t previewNodes = 0;
    std::size_t ccdCount = 1;
    std::size_t maxAddedOps = 0;
    std::size_t freeReadRoots = 0;
    std::size_t freeReadClones = 0;
    std::size_t repcutRoots = 0;
    std::size_t repcutClones = 0;
    std::size_t repcutAddedOps = 0;
    std::size_t repcutMultiBatches = 0;
    VectorBalanceStats outerBalance;
};

namespace outer_repcut_detail {

inline bool outerEnvBool(const char* name, bool defVal) noexcept {
    if (const auto* v = std::getenv(name); v && v[0] != '\0') {
        const std::string_view sv(v);
        if (sv == "0" || sv == "false" || sv == "off") return false;
        if (sv == "1" || sv == "true" || sv == "on") return true;
    }
    return defVal;
}

inline std::size_t outerEnvSize(const char* name, std::size_t defVal, std::size_t lo, std::size_t hi) noexcept {
    if (const auto* v = std::getenv(name); v && v[0] != '\0') {
        char* end = nullptr;
        const auto n = std::strtoull(v, &end, 10);
        if (end && end != v && n >= lo && n <= hi)
            return static_cast<std::size_t>(n);
    }
    return defVal;
}

inline double outerEnvDouble(const char* name, double defVal, double lo, double hi) noexcept {
    if (const auto* v = std::getenv(name); v && v[0] != '\0') {
        char* end = nullptr;
        const double d = std::strtod(v, &end);
        if (end && end != v && std::isfinite(d) && d >= lo && d <= hi)
            return d;
    }
    return defVal;
}

inline std::vector<int32_t> quantizeOuterWeights(std::span<const uint64_t> raw, uint64_t maxSum) {
    uint64_t sum = 0;
    for (auto w : raw)
        sum += std::max<uint64_t>(1, w);
    std::vector<int32_t> out(raw.size(), 1);
    if (sum == 0) return out;
    const double scale = sum > maxSum ? static_cast<double>(maxSum) / static_cast<double>(sum) : 1.0;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const double scaled = std::max(1.0, static_cast<double>(std::max<uint64_t>(1, raw[i])) * scale);
        out[i] = static_cast<int32_t>(std::min<double>(scaled, static_cast<double>(INT32_MAX / 4)));
    }
    return out;
}

} // namespace outer_repcut_detail

// Phase-4 Track 2B: 2D Double Partitioning Outer Vertical Layer inside splitEventWriteData().
// Strictly multi-CCD (schedule.cacheGroups > 1); 8T (1x8) bypasses 100% of this routine.
//   1. Solves Outer PO/State -> C-CCD partition on A2/A3 preview nodes via Mt-KaHyPar + Stage-A 4D Vector FM.
//   2. Pass A: Safe Intra-CCD `freeRead` (scalar registerReadPort cloned ONLY into same-CCD destinations
//      with zero WAR cycle / cross-state WAR amplification -> mathematically 0 new cross-CCD WAR edges!).
//   3. Pass B: Bounded Activity-Aware Cross-CCD Pure-Cone RepCut via Module A's exact Dinic closure
//      `guide::solveCcdRepCutClosure()`, strictly enforcing zero new remote imports, <= maxConeOps,
//      hard non-exempt op budget (default 0.5%, ceiling 5%), and 4D CCD balance <= 1.15x.
template <typename OwnershipT, typename CheapOpFn, typename CheapScalarReadFn, typename CloneableFn>
inline OuterRepCutStats runOuterCcdRepCutAndFreeRead(
    const core::Graph& graph,
    const Schedule& schedule,
    const EventAnalysis& events,
    const OwnershipT& ownership,
    std::span<const uint8_t> sharedPhase,
    std::span<const uint32_t> rank,
    std::vector<uint8_t>& reserved,
    const guide::Model* model,
    bool keepDeclared,
    CheapOpFn&& isCheapOp,
    CheapScalarReadFn&& isCheapScalarRead,
    CloneableFn&& isCloneable,
    std::vector<OuterRepCutSplit>& outSplits) {
    OuterRepCutStats stats;
    const std::size_t C = schedule.cacheGroups;
    if (C <= 1 || schedule.simThreads < C * 2)
        return stats;
    // Default ON for >= 4 CCDs (64T 8x8); default OFF on 2-CCD (16T) where #325 showed
    // freeRead DSU locks inflated W_Fast (overridable via GRHSIM_CCD_OUTER_PARTITION=1|0).
    if (!outer_repcut_detail::outerEnvBool("GRHSIM_CCD_OUTER_PARTITION", C >= 4))
        return stats;

    const bool enableFreeRead = outer_repcut_detail::outerEnvBool("GRHSIM_INTRA_CCD_FREE_READ", false);
    const std::size_t freeReadMaxFanout = outer_repcut_detail::outerEnvSize("GRHSIM_INTRA_CCD_FREE_READ_MAX_FANOUT", 8, 1, 32);
    const bool enableRepCut = outer_repcut_detail::outerEnvBool("GRHSIM_CCD_REPCUT", true);
    const std::size_t maxConeOps = outer_repcut_detail::outerEnvSize("GRHSIM_CCD_REPCUT_MAX_OPS", 32, 1, 128);
    const std::size_t maxConeDepth = outer_repcut_detail::outerEnvSize("GRHSIM_CCD_REPCUT_MAX_DEPTH", 8, 1, 16);
    const std::size_t maxRemoteCopies = outer_repcut_detail::outerEnvSize("GRHSIM_CCD_REPCUT_MAX_COPIES", 4, 1, 7);
    const bool enableMultiRoot = outer_repcut_detail::outerEnvBool("GRHSIM_CCD_REPCUT_MULTI", true);
    const std::size_t maxBatchRoots = outer_repcut_detail::outerEnvSize("GRHSIM_CCD_REPCUT_MAX_BATCH_ROOTS", 8, 1, 32);
    const std::size_t maxWindowOps = outer_repcut_detail::outerEnvSize("GRHSIM_CCD_REPCUT_MAX_WINDOW_OPS", 128, 32, 512);
    const double syncBaseTicks = outer_repcut_detail::outerEnvDouble("GRHSIM_CCD_REPCUT_SYNC_BASE", 180.0, 0.0, 1000.0);
    const double repcutBudget = std::min(
        outer_repcut_detail::outerEnvDouble("GRHSIM_CCD_REPCUT_BUDGET", 0.015, 0.0, 0.05),
        outer_repcut_detail::outerEnvDouble("GRHSIM_CCD_REPCUT_EPSILON", 0.05, 0.0, 0.05));
    const double minGainRatio = outer_repcut_detail::outerEnvDouble("GRHSIM_CCD_REPCUT_MIN_GAIN_RATIO", 1.25, 1.0, 10.0);
    if (!enableFreeRead && !enableRepCut)
        return stats;

    const std::size_t nv = ownership.representatives.size();
    if (nv < C * 4)
        return stats;

    const auto operations = graph.operations();
    if (operations.empty())
        return stats;
    const std::size_t maxAddedOps = static_cast<std::size_t>(
        std::floor(static_cast<double>(operations.size()) * repcutBudget));
    if (maxAddedOps == 0)
        return stats;

    stats.ran = true;
    stats.previewNodes = nv;
    stats.ccdCount = C;
    stats.maxAddedOps = maxAddedOps;

    const std::size_t maxOpIdx = sharedPhase.size();
    const auto ownerOf = [&](core::OperationId op) -> uint32_t {
        if (!op || op.index >= ownership.ownerByOp.size()) return UINT32_MAX;
        const uint32_t id = ownership.ownerByOp[op.index];
        return id < nv ? id : UINT32_MAX;
    };

    // 1. Collect operations per preview node, state writers/readers, and node metadata.
    std::vector<std::vector<core::OperationId>> nodeOps(nv);
    std::vector<uint8_t> nodeHasWrite(nv, 0);
    std::unordered_map<uint32_t, std::vector<uint32_t>> stateWriters; // stateDecl.index -> preview nodes
    std::unordered_map<uint32_t, std::vector<uint32_t>> stateReaders; // stateDecl.index -> preview nodes

    for (auto op : schedule.units) {
        const uint32_t u = ownerOf(op);
        if (u == UINT32_MAX) continue;
        nodeOps[u].push_back(op);
        const auto kind = graph.opKind(op);
        if (dialect::grhsim::isWriter(kind)) {
            nodeHasWrite[u] = 1;
            if (const auto decl = stateDeclaration(graph, op); decl)
                stateWriters[decl.index].push_back(u);
        } else if (kind == dialect::grh::op::registerReadPort ||
                   kind == dialect::grh::op::registerReadArrayPort) {
            if (const auto decl = stateDeclaration(graph, op); decl)
                stateReaders[decl.index].push_back(u);
        }
    }
    for (auto& [_, vec] : stateWriters) {
        std::ranges::sort(vec);
        vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
    }
    for (auto& [_, vec] : stateReaders) {
        std::ranges::sort(vec);
        vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
    }

    // Build per-node 4D linear workload loads & static costs.
    const bool hasGuide = model && model->sampleCount() > 0;
    const std::size_t wlCount = hasGuide ? std::min<std::size_t>(model->workloadCount(), 3) : 0;
    const std::size_t numDims = wlCount >= 2 ? (wlCount + 1) : 1;
    const auto wlWeights = hasGuide ? model->workloadWeights() : std::array<double, 4>{1.0, 0.0, 0.0, 0.0};

    std::vector<uint64_t> rawVWeights(nv, 1);
    std::vector<uint64_t> staticCosts(nv, 1);
    std::vector<Load4> nodeLoads(nv);
    for (std::size_t u = 0; u < nv; ++u) {
        uint64_t sc = 4;
        bool isColdSys = false;
        for (auto op : nodeOps[u]) {
            sc += guide::estimateEmissionSize(graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(1);
            const auto k = graph.opKind(op);
            if (k == dialect::grhsim::op::systemTask || k == dialect::grh::op::systemTask)
                isColdSys = true;
        }
        staticCosts[u] = sc;
        const double maxSane = static_cast<double>(std::max<uint64_t>(sc * 8, 65536));
        const double capSys = isColdSys
            ? static_cast<double>(std::clamp<uint64_t>(
                  hasGuide ? model->calibratedNodeWeight(sc, nodeOps[u]) : sc, 1, static_cast<uint64_t>(maxSane)))
            : maxSane;
        if (hasGuide && !nodeOps[u].empty()) {
            const auto wlMeans = model->nodeWorkloadMeanTicks(sc, nodeOps[u]);
            std::array<double, 4> clampedWl{};
            double meanSum = 0.0, wSum = 0.0;
            for (std::size_t w = 0; w < std::max<std::size_t>(1, wlCount); ++w) {
                clampedWl[w] = std::clamp(wlMeans[w], 0.0625, capSys);
                const double qw = wlWeights[w] > 0.0 ? wlWeights[w] : 1.0;
                meanSum += qw * clampedWl[w];
                wSum += qw;
            }
            const double overall = wSum > 0.0 ? (meanSum / wSum) : static_cast<double>(sc);
            Load4 ld{};
            if (wlCount >= 2) {
                for (std::size_t w = 0; w < wlCount; ++w)
                    ld.v[w] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(clampedWl[w] * 16.0)));
                ld.v[wlCount] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(overall * 16.0)));
            } else {
                ld.v[0] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(overall * 16.0)));
            }
            nodeLoads[u] = ld;
            // Pure 1/16-tick live work (zero static dead-code inflation!).
            rawVWeights[u] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(overall * 16.0)));
        } else {
            nodeLoads[u].v[0] = sc * 16;
            rawVWeights[u] = sc;
        }
    }
    // Scale-matched 15% static regularization on outer KM1 seed so outer CCDs stay <= 2.2x static balanced!
    if (hasGuide) {
        uint64_t sumLive = 0, sumStat = 0;
        for (std::size_t u = 0; u < nv; ++u) {
            sumLive += rawVWeights[u];
            sumStat += staticCosts[u];
        }
        if (sumLive > 0 && sumStat > 0) {
            const double statScale = 0.15 * static_cast<double>(sumLive) / static_cast<double>(sumStat);
            for (std::size_t u = 0; u < nv; ++u)
                rawVWeights[u] += static_cast<uint64_t>(std::llround(static_cast<double>(staticCosts[u]) * statScale));
        }
    }
    const auto vWeights = outer_repcut_detail::quantizeOuterWeights(rawVWeights, uint64_t{1} << 29);

    // 2. Build canonical outer hypergraph (data nets + state RW nets) + pure data DAG levels.
    struct RawNet {
        std::vector<uint32_t> pins;
        uint64_t weight = 1;
    };
    std::vector<RawNet> nets;
    nets.reserve(nv * 2 + stateWriters.size());
    std::vector<std::vector<uint32_t>> dataSucc(nv);
    std::vector<uint32_t> dataIndeg(nv, 0);

    auto emitNet = [&](std::vector<uint32_t> pins, uint64_t weight) {
        if (pins.size() < 2) return;
        std::ranges::sort(pins);
        pins.erase(std::unique(pins.begin(), pins.end()), pins.end());
        if (pins.size() < 2) return;
        nets.push_back({std::move(pins), std::max<uint64_t>(1, weight)});
    };

    constexpr std::size_t kFullPinLimit = 512;
    for (auto op : schedule.units) {
        const uint32_t pu = ownerOf(op);
        if (pu == UINT32_MAX) continue;
        for (auto val : graph.opResults(op)) {
            if (isImmutableConstantValue(graph, val, false)) continue;
            std::vector<uint32_t> cons;
            for (const auto& use : graph.valueUsers(val)) {
                const uint32_t cu = ownerOf(use.operation);
                if (cu != UINT32_MAX && cu != pu)
                    cons.push_back(cu);
            }
            if (cons.empty()) continue;
            std::ranges::sort(cons);
            cons.erase(std::unique(cons.begin(), cons.end()), cons.end());
            for (uint32_t cu : cons)
                dataSucc[pu].push_back(cu);
            // Phase-5 (#312 + #315): Replication-aware outer KM1 hyperedge weight in UNIFIED
            // Zen-4 physical tick units (matching Dinic CcdRepCut's savedComm & opRepCost!):
            //   c_comm(u) = 432 * p_toggle + 48 ticks (per remote CCD sync+payload)
            //   c_rep(u)  = p_wake * sz * 3.0 + sz * 2.5 + 4.0 ticks (per extra CCD copy)
            //   w_u^joint = min(c_rep(u), c_comm(u)) for RepCut-eligible producers, else c_comm(u).
            uint64_t w = 4;
            if (hasGuide) {
                const double toggleP = std::max(0.02, model->toggleProb(val));
                const double cCommTicks = 432.0 * toggleP + 48.0;
                double jointTicks = cCommTicks;
                if (enableRepCut && isCheapOp(graph, op) && isCloneable(op)) {
                    const uint64_t sz = guide::estimateEmissionSize(
                        graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(2);
                    const double wakeP = std::max(0.05, model->wakeProb(op));
                    const double cRepTicks = wakeP * static_cast<double>(sz) * 3.0 +
                                             static_cast<double>(sz) * 2.5 + 4.0;
                    jointTicks = std::min(cRepTicks, cCommTicks);
                }
                w = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(jointTicks * 10.0)));
            } else if (enableRepCut && isCheapOp(graph, op) && isCloneable(op)) {
                const uint64_t sz = guide::estimateEmissionSize(
                    graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(2);
                w = std::min<uint64_t>(w, std::max<uint64_t>(1, sz));
            }
            if (cons.size() + 1 <= kFullPinLimit) {
                cons.push_back(pu);
                emitNet(std::move(cons), w);
            } else {
                for (std::size_t s = 0; s < cons.size(); s += 256) {
                    const std::size_t e = std::min(cons.size(), s + 256);
                    std::vector<uint32_t> sub;
                    sub.reserve(e - s + 1);
                    sub.push_back(pu);
                    sub.insert(sub.end(), cons.begin() + static_cast<std::ptrdiff_t>(s),
                               cons.begin() + static_cast<std::ptrdiff_t>(e));
                    emitNet(std::move(sub), std::max<uint64_t>(1, w / 2));
                }
            }
        }
    }

    for (const auto& [declIdx, writers] : stateWriters) {
        if (writers.empty()) continue;
        std::vector<uint32_t> pins = writers;
        if (const auto it = stateReaders.find(declIdx); it != stateReaders.end())
            pins.insert(pins.end(), it->second.begin(), it->second.end());
        if (pins.size() < 2) continue;
        const uint64_t sw = hasGuide ? 250 : 6;
        if (pins.size() <= kFullPinLimit) {
            emitNet(std::move(pins), sw);
        } else {
            std::ranges::sort(pins);
            pins.erase(std::unique(pins.begin(), pins.end()), pins.end());
            const uint32_t anchor = writers.front();
            for (std::size_t s = 0; s < pins.size(); s += 256) {
                const std::size_t e = std::min(pins.size(), s + 256);
                std::vector<uint32_t> sub;
                sub.reserve(e - s + 1);
                sub.push_back(anchor);
                sub.insert(sub.end(), pins.begin() + static_cast<std::ptrdiff_t>(s),
                           pins.begin() + static_cast<std::ptrdiff_t>(e));
                emitNet(std::move(sub), std::max<uint64_t>(1, sw / 2));
            }
        }
    }

    // Merge canonical hyperedges.
    std::ranges::sort(nets, [](const RawNet& a, const RawNet& b) { return a.pins < b.pins; });
    std::vector<std::size_t> hgOffsets{0};
    std::vector<uint32_t> hgPins;
    std::vector<uint64_t> mergedW;
    for (std::size_t i = 0; i < nets.size();) {
        uint64_t wsum = nets[i].weight;
        std::size_t j = i + 1;
        while (j < nets.size() && nets[j].pins == nets[i].pins) {
            wsum = std::min<uint64_t>(uint64_t{1} << 40, wsum + nets[j].weight);
            ++j;
        }
        hgPins.insert(hgPins.end(), nets[i].pins.begin(), nets[i].pins.end());
        hgOffsets.push_back(hgPins.size());
        mergedW.push_back(wsum);
        i = j;
    }
    const auto hgEdgeW = outer_repcut_detail::quantizeOuterWeights(mergedW, uint64_t{1} << 29);

    // 3. Solve Outer PO/State -> C-CCD partition (KM1 + Stage-A 4D Vector FM).
    OuterCcdSolveInput solveIn;
    solveIn.vertexCount = nv;
    solveIn.ccdCount = C;
    solveIn.offsets = hgOffsets;
    solveIn.pins = hgPins;
    solveIn.edgeWeights = hgEdgeW;
    solveIn.vertexWeights = vWeights;
    solveIn.loads = nodeLoads;
    solveIn.numDims = numDims;
    solveIn.staticCosts = staticCosts;
    solveIn.imbalance = 0.03;
    solveIn.targetRatio = 1.10;
    solveIn.solverThreads = 8;

    std::vector<uint32_t> ccdOfNode;
    if (!solveOuterCcdPlacement(solveIn, ccdOfNode, &stats.outerBalance) || ccdOfNode.size() != nv) {
        stats.ran = false;
        return stats;
    }

    // Track live CCD 4D loads and pure-data topological levels (acyclic).
    std::vector<Load4> ccdLoad(C);
    for (std::size_t u = 0; u < nv; ++u)
        ccdLoad[ccdOfNode[u]].add(nodeLoads[u], numDims);
    const auto [balNum, balDen] = quantizeRatio(1.15);

    for (std::size_t u = 0; u < nv; ++u) {
        std::ranges::sort(dataSucc[u]);
        dataSucc[u].erase(std::unique(dataSucc[u].begin(), dataSucc[u].end()), dataSucc[u].end());
        for (uint32_t v : dataSucc[u]) ++dataIndeg[v];
    }
    std::vector<uint32_t> dataLevel(nv, 0), dataTail(nv, 0);
    uint32_t maxDataDepth = 1;
    {
        std::vector<uint32_t> q;
        q.reserve(nv);
        for (uint32_t u = 0; u < nv; ++u)
            if (dataIndeg[u] == 0) q.push_back(u);
        for (std::size_t qi = 0; qi < q.size(); ++qi) {
            const uint32_t u = q[qi];
            for (uint32_t v : dataSucc[u]) {
                dataLevel[v] = std::max(dataLevel[v], dataLevel[u] + 1);
                if (--dataIndeg[v] == 0) q.push_back(v);
            }
        }
        for (auto it = q.rbegin(); it != q.rend(); ++it) {
            const uint32_t u = *it;
            uint32_t mx = 0;
            for (uint32_t v : dataSucc[u])
                mx = std::max(mx, dataTail[v] + 1);
            dataTail[u] = mx;
            maxDataDepth = std::max(maxDataDepth, dataLevel[u] + dataTail[u] + 1);
        }
    }

    // Compute unique state owner CCD & unique preview writer node per registerDecl.
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> uniqueStateOwner; // declIdx -> (ccd, writerNode)
    for (const auto& [declIdx, writers] : stateWriters) {
        if (writers.size() == 1) {
            const uint32_t wNode = writers.front();
            uniqueStateOwner.emplace(declIdx, std::pair{ccdOfNode[wNode], wNode});
        }
    }
    // Quick lookup: does preview node `dst` already read `declIdx`?
    std::unordered_set<uint64_t> nodeAlreadyReadsState;
    for (const auto& [declIdx, readers] : stateReaders) {
        for (uint32_t rNode : readers)
            nodeAlreadyReadsState.insert((static_cast<uint64_t>(rNode) << 32) | declIdx);
    }

    // Tentative DSU over preview nodes to prevent giant equality components (<= 64 nodes, <= 10% CCD load).
    std::vector<uint32_t> dsuParent(nv);
    std::iota(dsuParent.begin(), dsuParent.end(), 0u);
    std::vector<uint32_t> dsuSize(nv, 1);
    std::vector<uint64_t> dsuWeight(nv, 0);
    uint64_t totalPrimaryW = 0;
    for (std::size_t u = 0; u < nv; ++u) {
        dsuWeight[u] = nodeLoads[u].v[numDims - 1];
        totalPrimaryW += dsuWeight[u];
    }
    const uint64_t maxAtomWeight = std::max<uint64_t>(1, totalPrimaryW / (C * 10));
    auto dsuFind = [&](uint32_t x) {
        while (dsuParent[x] != x) {
            dsuParent[x] = dsuParent[dsuParent[x]];
            x = dsuParent[x];
        }
        return x;
    };
    auto dsuCanUnite = [&](uint32_t a, uint32_t b) -> bool {
        a = dsuFind(a);
        b = dsuFind(b);
        if (a == b) return true;
        return (dsuSize[a] + dsuSize[b] <= 64) && (dsuWeight[a] + dsuWeight[b] <= maxAtomWeight);
    };
    auto dsuUnite = [&](uint32_t a, uint32_t b) {
        a = dsuFind(a);
        b = dsuFind(b);
        if (a == b) return;
        if (dsuSize[a] < dsuSize[b]) std::swap(a, b);
        dsuParent[b] = a;
        dsuSize[a] += dsuSize[b];
        dsuWeight[a] += dsuWeight[b];
    };

    std::size_t addedOps = 0;

    // 4. Pass A: Safe Intra-CCD `freeRead` (strictly same-CCD, zero-cycle, zero-xcWAR!).
    // Prioritize HOT scalar reads and reserve at least 50% of maxAddedOps for Pass B RepCut!
    const std::size_t maxFreeReadOps = std::min<std::size_t>(4096, maxAddedOps / 2);
    if (enableFreeRead && maxFreeReadOps > 0) {
        struct ReadCand {
            double prio = 0.0;
            core::OperationId op;
        };
        std::vector<ReadCand> readCands;
        for (const auto producer : schedule.units) {
            if (producer.index >= maxOpIdx || reserved[producer.index]) continue;
            if (!isCheapScalarRead(graph, producer) || !isCloneable(producer)) continue;
            const auto results = graph.opResults(producer);
            if (results.size() != 1) continue;
            const auto uses = graph.valueUsers(results.front()).size();
            if (uses < 2) continue;
            const double wp = hasGuide ? model->wakeProb(producer) : 0.25;
            if (hasGuide && wp < 0.02) continue; // Focus on hot/warm reads (skip cold noise!)
            const double prio = wp * (uses == 2 ? 2.0 : 1.0);
            readCands.push_back({prio, producer});
        }
        std::ranges::sort(readCands, [](const ReadCand& a, const ReadCand& b) {
            if (a.prio != b.prio) return a.prio > b.prio;
            return a.op.index < b.op.index;
        });

        for (const auto& rc : readCands) {
            const auto producer = rc.op;
            if (stats.freeReadClones >= maxFreeReadOps || addedOps >= maxAddedOps) break;
            if (reserved[producer.index]) continue;
            const auto results = graph.opResults(producer);
            const auto val = results.front();
            const auto uses = graph.valueUsers(val);

            const auto stDecl = stateDeclaration(graph, producer);
            if (!stDecl) continue;
            const auto itOwner = uniqueStateOwner.find(stDecl.index);
            if (itOwner == uniqueStateOwner.end()) continue;
            const auto [cState, wNode] = itOwner->second;
            const uint32_t srcNode = ownerOf(producer);

            std::map<uint32_t, std::vector<OuterRepCutReader>> eligibleGroups;
            std::size_t ineligibleDestinations = 0;
            std::unordered_set<uint32_t> badDests;
            for (const auto& use : uses) {
                const auto op = use.operation;
                const auto* reader = events.find(op);
                if (!reader || reader->userEvent == emptyEvent || !events.isComputeUse(op, use.operandIndex)) {
                    ++ineligibleDestinations;
                    continue;
                }
                const uint32_t dst = ownerOf(op);
                if (dst == UINT32_MAX || dst == srcNode) {
                    ++ineligibleDestinations;
                    continue;
                }
                const auto domain = reader->selfEvent == emptyEvent ? reader->userEvent : reader->selfEvent;
                const bool gateOk = events.event(domain).kind == EventKind::Gate;
                const bool safeSameCcd = (ccdOfNode[dst] == cState);
                // Zero-WAR-amplification & zero-cycle guard (Astra §3.2):
                // - Level 1: dst == wNode or dst already reads stDecl (0 new WAR edges!)
                // - Pure comb: !nodeHasWrite[dst] and dataLevel[dst] <= dataLevel[wNode] (guaranteed acyclic!)
                const bool alreadyHasWar = (dst == wNode) ||
                    nodeAlreadyReadsState.contains((static_cast<uint64_t>(dst) << 32) | stDecl.index);
                const bool safePureComb = (!nodeHasWrite[dst]) && (dataLevel[dst] <= dataLevel[wNode]);
                if (!safeSameCcd || !gateOk ||
                    ownership.decodeFamilyByNode[dst] != UINT32_MAX ||
                    sharedPhase[op.index] ||
                    events.outsideUserReasons(op, use.operandIndex) ||
                    (!alreadyHasWar && !safePureComb)) {
                    badDests.insert(dst);
                    ++ineligibleDestinations;
                    continue;
                }
                eligibleGroups[dst].push_back({op, use.operandIndex});
            }
            for (uint32_t bad : badDests) eligibleGroups.erase(bad);
            if (eligibleGroups.empty()) continue;

            // Leave at least one consumer on the original read if all consumers were eligible.
            if (ineligibleDestinations == 0) {
                if (eligibleGroups.size() <= 1) continue;
                auto origIt = eligibleGroups.begin();
                eligibleGroups.erase(origIt);
            }
            if (eligibleGroups.size() > freeReadMaxFanout) continue;
            if (stats.freeReadClones + eligibleGroups.size() > maxFreeReadOps ||
                addedOps + eligibleGroups.size() > maxAddedOps) continue;

            // Verify DSU atom bounds for all destinations before accepting.
            bool dsuOk = true;
            for (const auto& [dst, _] : eligibleGroups) {
                if (!dsuCanUnite(dst, wNode)) { dsuOk = false; break; }
            }
            if (!dsuOk) continue;

            for (const auto& [dst, readers] : eligibleGroups) {
                outSplits.push_back({{producer}, readers, /*isScalarRead=*/true});
                for (const auto& r : readers)
                    if (r.operation.index < reserved.size())
                        reserved[r.operation.index] = 1;
                dsuUnite(dst, wNode);
                ++addedOps;
                ++stats.freeReadClones;
            }
            reserved[producer.index] = 1;
            ++stats.freeReadRoots;
        }
    }

    // 5. Pass B (P6C.3a): Multi-Root Shared Dinic Closure per target CCD.
    // Groups cross-CCD pure roots targeting the same dstCcd that share 1-2 hop upstream ops into
    // a single Dinic flow graph so shared upstream cones are charged ONCE across the batch and
    // cloned ONCE per dstCcd, while preserving ALL 5 hard gates (budget, gain ratio, zero new
    // remote imports, no reader-rewritten clone hazards, and 4D CCD balance <= 1.15x).
    if (enableRepCut && addedOps < maxAddedOps && C <= 64) {
        // Dense value availability bitmask across CCDs (bit c set iff val is constant, produced on c,
        // or already consumed by at least one compute op on c).
        const auto allVals = graph.values();
        std::size_t maxValIdx = 0;
        for (auto v : allVals)
            if (v.index > maxValIdx) maxValIdx = v.index;
        std::vector<uint64_t> valAvailMask(maxValIdx + 1, 0);
        for (auto v : allVals) {
            if (isImmutableConstantValue(graph, v, keepDeclared)) {
                valAvailMask[v.index] = ~uint64_t{0};
                continue;
            }
            if (const auto def = graph.valueDef(v); def) {
                const uint32_t pu = ownerOf(def);
                if (pu != UINT32_MAX)
                    valAvailMask[v.index] |= (uint64_t{1} << ccdOfNode[pu]);
            }
            for (const auto& use : graph.valueUsers(v)) {
                const uint32_t cu = ownerOf(use.operation);
                if (cu != UINT32_MAX)
                    valAvailMask[v.index] |= (uint64_t{1} << ccdOfNode[cu]);
            }
        }

        // Collect & rank cross-CCD pure boundary roots by saved cross-CCD communication impact.
        struct RootCand {
            double priority = 0.0;
            core::OperationId op;
            core::ValueId val;
            uint32_t rootCcd = 0;
            uint64_t remoteCcdMask = 0;
            uint64_t savedComm = 0;
        };
        constexpr uint64_t kScale = 100;
        std::vector<RootCand> roots;
        for (auto op : schedule.units) {
            if (op.index >= maxOpIdx || reserved[op.index]) continue;
            if (!isCheapOp(graph, op) || !isCloneable(op)) continue;
            const auto results = graph.opResults(op);
            if (results.size() != 1) continue;
            const auto val = results.front();
            const uint32_t pu = ownerOf(op);
            if (pu == UINT32_MAX) continue;
            const uint32_t rootCcd = ccdOfNode[pu];
            const uint64_t mask = valAvailMask[val.index];
            const uint64_t remoteMask = mask & ~(uint64_t{1} << rootCcd);
            if (remoteMask == 0) continue;
            const std::size_t nRemote = static_cast<std::size_t>(std::popcount(remoteMask));
            if (nRemote > maxRemoteCopies) continue;
            const double tog = hasGuide ? std::max(0.02, model->toggleProb(val)) : 0.25;
            const uint32_t pathDepth = dataLevel[pu] + dataTail[pu] + 1;
            const double slackFrac = pathDepth < maxDataDepth
                ? static_cast<double>(maxDataDepth - pathDepth) / static_cast<double>(std::max<uint32_t>(1, maxDataDepth))
                : 0.0;
            const double cpWeight = 1.0 + 3.0 * std::exp(-slackFrac / 0.15);
            const uint64_t savedComm = std::max<uint64_t>(
                kScale, static_cast<uint64_t>(std::llround((432.0 * tog + syncBaseTicks) * static_cast<double>(kScale))));
            roots.push_back({tog * static_cast<double>(nRemote) * cpWeight, op, val, rootCcd, remoteMask, savedComm});
        }
        std::ranges::sort(roots, [](const RootCand& a, const RootCand& b) {
            if (a.priority != b.priority) return a.priority > b.priority;
            return a.op.index < b.op.index;
        });

        // Pre-group eligible compute readers per (dstCcd, rootIdx).
        struct DstRootEntry {
            std::size_t rootIdx = 0;
            std::vector<OuterRepCutReader> readers;
        };
        std::vector<std::vector<DstRootEntry>> perDstCands(C);
        std::array<std::vector<OuterRepCutReader>, 64> tmpReaders;
        std::array<uint8_t, 64> tmpPinned{};
        for (std::size_t ri = 0; ri < roots.size(); ++ri) {
            const auto& rc = roots[ri];
            for (uint32_t c = 0; c < C; ++c) {
                tmpReaders[c].clear();
                tmpPinned[c] = 0;
            }
            for (const auto& use : graph.valueUsers(rc.val)) {
                const auto uop = use.operation;
                const uint32_t cu = ownerOf(uop);
                if (cu == UINT32_MAX) continue;
                const uint32_t c = ccdOfNode[cu];
                if (c == rc.rootCcd) continue;
                const auto* reader = events.find(uop);
                if (!reader || reader->userEvent == emptyEvent || !events.isComputeUse(uop, use.operandIndex)) {
                    tmpPinned[c] = 1;
                    continue;
                }
                const auto domain = reader->selfEvent == emptyEvent ? reader->userEvent : reader->selfEvent;
                if (events.event(domain).kind != EventKind::Gate ||
                    ownership.decodeFamilyByNode[cu] != UINT32_MAX ||
                    sharedPhase[uop.index] ||
                    events.outsideUserReasons(uop, use.operandIndex)) {
                    tmpPinned[c] = 1;
                    continue;
                }
                tmpReaders[c].push_back({uop, use.operandIndex});
            }
            for (uint32_t c = 0; c < C; ++c) {
                if (((rc.remoteCcdMask >> c) & 1ULL) == 0) continue;
                if (tmpPinned[c] || tmpReaders[c].empty()) continue;
                perDstCands[c].push_back({ri, std::move(tmpReaders[c])});
            }
        }

        // Track ops whose operands were rewritten by an accepted split: they must NOT be cloned later.
        std::vector<uint8_t> readerRewritten(maxOpIdx, 0);
        std::vector<uint8_t> rootAcceptedAny(roots.size(), 0);
        std::vector<core::OperationId> window;
        std::unordered_map<uint32_t, uint32_t> opToWinIdx;
        std::vector<guide::CcdRepCutArc> arcs;
        std::vector<uint8_t> sourceSide;
        std::size_t multiRootBatches = 0;

        for (uint32_t dstCcd = 0; dstCcd < C && addedOps < maxAddedOps; ++dstCcd) {
            const auto& cands = perDstCands[dstCcd];
            if (cands.empty()) continue;
            const uint64_t dstBit = uint64_t{1} << dstCcd;

            // Build fast 2-hop upstream def signature per candidate on dstCcd to cluster roots sharing a cone.
            std::vector<std::vector<uint32_t>> candSig;
            std::unordered_map<uint32_t, std::vector<std::size_t>> defToCands;
            if (enableMultiRoot && maxBatchRoots > 1 && cands.size() > 1) {
                candSig.resize(cands.size());
                for (std::size_t ci = 0; ci < cands.size(); ++ci) {
                    const auto rootOp = roots[cands[ci].rootIdx].op;
                    auto& sig = candSig[ci];
                    auto collectUp = [&](core::OperationId cur, int hops, auto&& self) -> void {
                        if (hops <= 0 || sig.size() >= 16) return;
                        for (auto inp : graph.opOperands(cur)) {
                            if (inp.index < valAvailMask.size() && (valAvailMask[inp.index] & dstBit) != 0)
                                continue;
                            const auto def = graph.valueDef(inp);
                            if (!def || def.index >= maxOpIdx || reserved[def.index] || readerRewritten[def.index])
                                continue;
                            if (!isCheapOp(graph, def) || !isCloneable(def)) continue;
                            if (std::ranges::find(sig, def.index) == sig.end()) {
                                sig.push_back(def.index);
                                if (sig.size() >= 16) return;
                            }
                            self(def, hops - 1, self);
                        }
                    };
                    collectUp(rootOp, 2, collectUp);
                    for (uint32_t dIdx : sig)
                        defToCands[dIdx].push_back(ci);
                }
            }

            std::vector<uint8_t> candDone(cands.size(), 0);
            std::vector<uint8_t> peerTries(cands.size(), 0);
            std::vector<std::size_t> batch;
            batch.reserve(maxBatchRoots);

            for (std::size_t ci = 0; ci < cands.size() && addedOps < maxAddedOps; ++ci) {
                if (candDone[ci]) continue;
                const auto& seedRc = roots[cands[ci].rootIdx];
                if (reserved[seedRc.op.index] || readerRewritten[seedRc.op.index]) {
                    candDone[ci] = 1;
                    continue;
                }
                candDone[ci] = 1;

                batch.clear();
                batch.push_back(ci);
                if (enableMultiRoot && maxBatchRoots > 1 && !candSig.empty()) {
                    std::unordered_map<std::size_t, uint32_t> overlapCount;
                    for (uint32_t dIdx : candSig[ci]) {
                        const auto it = defToCands.find(dIdx);
                        if (it == defToCands.end()) continue;
                        for (std::size_t cj : it->second) {
                            if (cj == ci || candDone[cj] || peerTries[cj] >= 2) continue;
                            const auto& peerOp = roots[cands[cj].rootIdx].op;
                            if (reserved[peerOp.index] || readerRewritten[peerOp.index]) continue;
                            ++overlapCount[cj];
                        }
                    }
                    if (!overlapCount.empty()) {
                        std::vector<std::pair<uint32_t, std::size_t>> peers;
                        peers.reserve(overlapCount.size());
                        for (const auto& [cj, cnt] : overlapCount)
                            peers.emplace_back(cnt, cj);
                        std::ranges::sort(peers, [&](const auto& a, const auto& b) {
                            if (a.first != b.first) return a.first > b.first;
                            return a.second < b.second; // cands already sorted by priority desc
                        });
                        for (const auto& [_, cj] : peers) {
                            if (batch.size() >= maxBatchRoots) break;
                            batch.push_back(cj);
                            ++peerTries[cj];
                        }
                    }
                }

                // Collect all consumer preview nodes across the batch for safe same-CCD scalar read checks.
                std::vector<uint32_t> batchDstNodes;
                for (std::size_t cj : batch) {
                    for (const auto& rdr : cands[cj].readers) {
                        const uint32_t du = ownerOf(rdr.operation);
                        if (du != UINT32_MAX) batchDstNodes.push_back(du);
                    }
                }
                std::ranges::sort(batchDstNodes);
                batchDstNodes.erase(std::unique(batchDstNodes.begin(), batchDstNodes.end()), batchDstNodes.end());

                auto isSafeSameCcdRead = [&](core::OperationId defOp) -> bool {
                    if (!isCheapScalarRead(graph, defOp) || !isCloneable(defOp)) return false;
                    const auto decl = stateDeclaration(graph, defOp);
                    if (!decl) return false;
                    const auto itO = uniqueStateOwner.find(decl.index);
                    if (itO == uniqueStateOwner.end() || itO->second.first != dstCcd) return false;
                    const uint32_t wNode = itO->second.second;
                    for (uint32_t du : batchDstNodes) {
                        const bool alreadyWar = (du == wNode) ||
                            nodeAlreadyReadsState.contains((static_cast<uint64_t>(du) << 32) | decl.index);
                        if (!alreadyWar && (nodeHasWrite[du] || dataLevel[du] > dataLevel[wNode]))
                            return false;
                    }
                    return true;
                };

                // Collect bounded union backward pure SSA window W from ALL roots in batch.
                window.clear();
                opToWinIdx.clear();
                struct BfsItem { core::OperationId op; std::size_t depth; };
                std::queue<BfsItem> bfs;
                std::vector<uint32_t> rootWinIdx(batch.size(), UINT32_MAX);
                for (std::size_t bi = 0; bi < batch.size(); ++bi) {
                    const auto rop = roots[cands[batch[bi]].rootIdx].op;
                    if (const auto it = opToWinIdx.find(rop.index); it != opToWinIdx.end()) {
                        rootWinIdx[bi] = it->second;
                    } else {
                        const uint32_t idx = static_cast<uint32_t>(window.size());
                        opToWinIdx.emplace(rop.index, idx);
                        window.push_back(rop);
                        rootWinIdx[bi] = idx;
                        bfs.push({rop, 0});
                    }
                }

                const std::size_t effWindowCap = batch.size() > 1 ? maxWindowOps : std::min(maxWindowOps, maxConeOps * 2);
                while (!bfs.empty() && window.size() < effWindowCap) {
                    const auto [cur, d] = bfs.front();
                    bfs.pop();
                    if (d >= maxConeDepth) continue;
                    if (isCheapScalarRead(graph, cur)) continue; // Scalar read is a cone leaf!
                    for (auto inp : graph.opOperands(cur)) {
                        if (inp.index < valAvailMask.size() && (valAvailMask[inp.index] & dstBit) != 0)
                            continue; // Already available on dstCcd!
                        const auto def = graph.valueDef(inp);
                        if (!def || def.index >= maxOpIdx || reserved[def.index] || readerRewritten[def.index])
                            continue;
                        if (opToWinIdx.contains(def.index)) continue;
                        const bool pureOk = isCheapOp(graph, def) && isCloneable(def);
                        const bool sameReadOk = !pureOk && isSafeSameCcdRead(def);
                        if (!pureOk && !sameReadOk) continue;
                        const uint32_t idx = static_cast<uint32_t>(window.size());
                        opToWinIdx.emplace(def.index, idx);
                        window.push_back(def);
                        if (pureOk) bfs.push({def, d + 1});
                        if (window.size() >= effWindowCap) break;
                    }
                }

                // Construct exact Multi-Root Shared Dinic min-cut closure problem:
                // Vertices:
                //   0 = source (replicated/local on dstCcd)
                //   1 = sink (stays remote)
                //   2 .. 2+B-1 = demand vertices for each root in batch
                //   2+B .. 2+B+|W|-1 = shared window op vertices (each shared op charged ONCE!)
                const uint32_t B = static_cast<uint32_t>(batch.size());
                const uint32_t winBase = 2u + B;
                const uint32_t numV = static_cast<uint32_t>(winBase + window.size());
                arcs.clear();
                std::vector<uint64_t> opRepCost(window.size(), kScale);
                uint64_t finiteSum = 0;
                for (std::size_t bi = 0; bi < batch.size(); ++bi)
                    finiteSum += roots[cands[batch[bi]].rootIdx].savedComm;
                for (std::size_t wi = 0; wi < window.size(); ++wi) {
                    const auto wop = window[wi];
                    const uint64_t sz = guide::estimateEmissionSize(
                        graph.opKind(wop), guide::emissionSizeWidth(graph, wop)).value_or(2);
                    const double wakeP = hasGuide ? std::max(0.05, model->wakeProb(wop)) : 0.35;
                    const double ticks = wakeP * static_cast<double>(sz) * 3.0 + static_cast<double>(sz) * 2.5 + 4.0;
                    const uint64_t c = std::max<uint64_t>(kScale, static_cast<uint64_t>(std::llround(ticks * static_cast<double>(kScale))));
                    opRepCost[wi] = c;
                    finiteSum += c;
                }
                const uint64_t infCap = finiteSum + kScale;
                for (uint32_t bi = 0; bi < B; ++bi) {
                    const uint64_t sc = roots[cands[batch[bi]].rootIdx].savedComm;
                    arcs.push_back({0u, 2u + bi, infCap});
                    arcs.push_back({2u + bi, winBase + rootWinIdx[bi], sc});
                }

                for (std::size_t wi = 0; wi < window.size(); ++wi) {
                    const uint32_t vid = winBase + static_cast<uint32_t>(wi);
                    arcs.push_back({vid, 1u, opRepCost[wi]});
                    if (isCheapScalarRead(graph, window[wi]))
                        continue; // Safe same-CCD scalar read leaf requires no external SSA inputs!
                    for (auto inp : graph.opOperands(window[wi])) {
                        if (inp.index < valAvailMask.size() && (valAvailMask[inp.index] & dstBit) != 0)
                            continue; // Already local/imported on dstCcd!
                        const auto def = graph.valueDef(inp);
                        if (def) {
                            if (const auto it = opToWinIdx.find(def.index); it != opToWinIdx.end()) {
                                arcs.push_back({vid, winBase + it->second, infCap});
                                continue;
                            }
                        }
                        // Uncloneable/remote leaf not available on dstCcd -> forbid replicating vid!
                        arcs.push_back({vid, 1u, infCap});
                    }
                }

                sourceSide.assign(numV, 0);
                guide::CcdRepCutProblem prob{
                    .vertexCount = numV,
                    .arcCount = static_cast<uint32_t>(arcs.size()),
                    .source = 0u,
                    .sink = 1u,
                    .arcs = arcs.data(),
                };
                guide::CcdRepCutSolution sol{
                    .cutCost = 0,
                    .sourceSide = sourceSide.data(),
                };
                if (!guide::solveCcdRepCutClosure(prob, sol))
                    continue;

                // Collect accepted roots in the optimal Dinic closure.
                std::vector<std::size_t> acceptedBi;
                uint64_t totalSavedComm = 0;
                for (std::size_t bi = 0; bi < batch.size(); ++bi) {
                    if (sourceSide[winBase + rootWinIdx[bi]]) {
                        acceptedBi.push_back(bi);
                        totalSavedComm += roots[cands[batch[bi]].rootIdx].savedComm;
                    }
                }
                if (acceptedBi.empty()) continue;

                // Prune cone strictly to ops backward-reachable from accepted roots within sourceSide.
                std::vector<uint8_t> inCone(window.size(), 0);
                std::vector<uint32_t> reachQ;
                for (std::size_t bi : acceptedBi) {
                    const uint32_t rwi = rootWinIdx[bi];
                    if (!inCone[rwi]) {
                        inCone[rwi] = 1;
                        reachQ.push_back(rwi);
                    }
                }
                for (std::size_t qi = 0; qi < reachQ.size(); ++qi) {
                    const uint32_t wi = reachQ[qi];
                    if (isCheapScalarRead(graph, window[wi])) continue;
                    for (auto inp : graph.opOperands(window[wi])) {
                        if (inp.index < valAvailMask.size() && (valAvailMask[inp.index] & dstBit) != 0)
                            continue;
                        if (const auto def = graph.valueDef(inp); def) {
                            if (const auto it = opToWinIdx.find(def.index); it != opToWinIdx.end()) {
                                const uint32_t dwi = it->second;
                                if (sourceSide[winBase + dwi] && !inCone[dwi]) {
                                    inCone[dwi] = 1;
                                    reachQ.push_back(dwi);
                                }
                            }
                        }
                    }
                }

                std::vector<core::OperationId> cone;
                cone.reserve(reachQ.size());
                uint64_t totalCopyCost = 0;
                for (std::size_t wi = 0; wi < window.size(); ++wi) {
                    if (inCone[wi]) {
                        cone.push_back(window[wi]);
                        totalCopyCost += opRepCost[wi];
                    }
                }
                const std::size_t maxBatchConeOps = std::min<std::size_t>(
                    maxWindowOps, maxConeOps * std::min<std::size_t>(acceptedBi.size(), 3));
                if (cone.empty() || cone.size() > maxBatchConeOps) continue;
                if (addedOps + cone.size() > maxAddedOps) continue;
                if (static_cast<double>(totalSavedComm) < minGainRatio * static_cast<double>(totalCopyCost))
                    continue;

                // Gate 3: Double-check ZERO new cross-CCD imports & zero reserved/rewritten ops in cone!
                std::unordered_set<uint32_t> coneVals;
                bool coneClean = true;
                for (auto cop : cone) {
                    if (reserved[cop.index] || readerRewritten[cop.index]) {
                        coneClean = false;
                        break;
                    }
                    coneVals.insert(graph.opResults(cop).front().index);
                }
                if (!coneClean) continue;
                bool zeroNewImports = true;
                for (auto cop : cone) {
                    if (isCheapScalarRead(graph, cop)) continue;
                    for (auto inp : graph.opOperands(cop)) {
                        if (coneVals.contains(inp.index)) continue;
                        if (inp.index >= valAvailMask.size() || (valAvailMask[inp.index] & dstBit) == 0) {
                            zeroNewImports = false;
                            break;
                        }
                    }
                    if (!zeroNewImports) break;
                }
                if (!zeroNewImports) continue;

                // Gate 5: Check destination CCD 4D load stays balanced (<= 1.15x).
                Load4 coneLoad{};
                for (auto cop : cone) {
                    const uint64_t sz = guide::estimateEmissionSize(
                        graph.opKind(cop), guide::emissionSizeWidth(graph, cop)).value_or(2);
                    const uint64_t addTicks = std::max<uint64_t>(1, sz * 16);
                    for (std::size_t d = 0; d < numDims; ++d) coneLoad.v[d] += addTicks;
                }
                bool balOk = true;
                for (std::size_t d = 0; d < numDims; ++d) {
                    uint64_t lo = UINT64_MAX, hi = 0;
                    for (std::size_t c = 0; c < C; ++c) {
                        const uint64_t v = ccdLoad[c].v[d] + (c == dstCcd ? coneLoad.v[d] : 0);
                        lo = std::min(lo, v);
                        hi = std::max(hi, v);
                    }
                    if (!exactRatioLe(hi, lo, balNum, balDen)) {
                        uint64_t oldHi = 0;
                        for (std::size_t c = 0; c < C; ++c) oldHi = std::max(oldHi, ccdLoad[c].v[d]);
                        if (ccdLoad[dstCcd].v[d] + coneLoad.v[d] > oldHi) {
                            balOk = false;
                            break;
                        }
                    }
                }
                if (!balOk) continue;

                std::ranges::sort(cone, {}, [&](core::OperationId op) { return rank[op.index]; });
                std::vector<OuterRepCutReader> combinedReaders;
                for (std::size_t bi : acceptedBi) {
                    const auto& rdrs = cands[batch[bi]].readers;
                    combinedReaders.insert(combinedReaders.end(), rdrs.begin(), rdrs.end());
                    candDone[batch[bi]] = 1;
                    rootAcceptedAny[cands[batch[bi]].rootIdx] = 1;
                }
                for (const auto& r : combinedReaders)
                    if (r.operation.index < readerRewritten.size())
                        readerRewritten[r.operation.index] = 1;

                outSplits.push_back({std::move(cone), std::move(combinedReaders), /*isScalarRead=*/false});
                addedOps += outSplits.back().cone.size();
                stats.repcutAddedOps += outSplits.back().cone.size();
                stats.repcutClones += acceptedBi.size();
                if (acceptedBi.size() > 1) ++multiRootBatches;
                ccdLoad[dstCcd].add(coneLoad, numDims);
            }
        }
        for (uint8_t a : rootAcceptedAny)
            if (a) ++stats.repcutRoots;
        stats.repcutMultiBatches = multiRootBatches;
    }

    if (outer_repcut_detail::outerEnvBool("GRHSIM_CCD_REPCUT_DEBUG", false) ||
        outer_repcut_detail::outerEnvBool("GRHSIM_MTASK_DEBUG", false)) {
        std::fprintf(stderr,
                     "[mtask-dbg-outer-2d] previewNodes=%zu C=%zu budget=%zu freeRead(roots=%zu,clones=%zu) repcut(roots=%zu,clones=%zu,ops=%zu,multiBatches=%zu) outerBal=[",
                     stats.previewNodes, stats.ccdCount, stats.maxAddedOps,
                     stats.freeReadRoots, stats.freeReadClones,
                     stats.repcutRoots, stats.repcutClones, stats.repcutAddedOps, stats.repcutMultiBatches);
        for (std::size_t d = 0; d < stats.outerBalance.numDims; ++d)
            std::fprintf(stderr, "%s%.3f", d ? "," : "", stats.outerBalance.ratiosAfter[d]);
        std::fprintf(stderr, "]\n");
    }

    return stats;
}

} // namespace wolvrix::lib::transform::partition

#endif
