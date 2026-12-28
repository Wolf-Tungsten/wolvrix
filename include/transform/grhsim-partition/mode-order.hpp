#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_MODE_ORDER_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_MODE_ORDER_HPP

#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/model.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::partition {

struct ModeSlotOrderStats {
    std::size_t tasksProcessed = 0;
    std::size_t tasksReordered = 0;
    std::size_t directNodes = 0;
    std::size_t fullDirectBytesBefore = 0;
    std::size_t fullDirectBytesAfter = 0;
    std::size_t sigGroupedPairsBefore = 0;
    std::size_t sigGroupedPairsAfter = 0;
};

namespace mode_order_detail {

inline uint64_t hashCombine64(uint64_t h, uint64_t v) noexcept {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

inline uint64_t computeStructuralEventSig(const Node& node) noexcept {
    uint64_t h = 0x517cc1b727220a95ULL;
    const uint64_t ek = node.snEvent ? static_cast<uint64_t>(node.snEvent->kind) : 99ULL;
    h = hashCombine64(h, ek);
    h = hashCombine64(h, static_cast<uint64_t>(node.kind));
    if (node.snEvent) {
        for (const auto& op : node.snEvent->detectors)
            h = hashCombine64(h, static_cast<uint64_t>(op.index));
    }
    if (!node.decodeFamilies.empty()) {
        h = hashCombine64(h, 0xdec0deULL);
        for (auto fam : node.decodeFamilies)
            h = hashCombine64(h, static_cast<uint64_t>(fam));
    }
    return h;
}

} // namespace mode_order_detail

// Phase-4 P4.2: Topologically Safe, Byte-Aware Intra-MTask Slot Packing.
// Runs AFTER final MTask IDs, blocker splits, and `slotBegin` offsets are fixed.
// Reconstructs the exact induced intra-MTask DAG from all data, state (WAR/WAW),
// and unrelaxed external-effect dependencies, then emits a valid Kahn topological
// order that packs All-Direct 8-slot bytes and identical-signature G4 runs while
// keeping decodeFamily/Call/effect members strictly ordered.
template <typename VisitEdgesFn>
inline ModeSlotOrderStats reorderTaskSlotsByteAware(
    const core::Graph& graph,
    const Schedule& schedule,
    const guide::Model* model,
    std::vector<MTask>& tasks,
    std::vector<NodeId>& compute,
    const std::vector<uint32_t>& origRank,
    VisitEdgesFn&& visitEdgesFn,
    double minDirectProb = 0.25) {
    ModeSlotOrderStats stats;
    const std::size_t n = schedule.nodes.size();
    const std::size_t numTasks = tasks.size();
    if (numTasks == 0 || compute.size() != n)
        return stats;

    // Map each original node -> (taskIndex, localIndexInTask).
    std::vector<uint32_t> ownerTask(n, UINT32_MAX);
    std::vector<uint32_t> localIdx(n, 0);
    for (uint32_t ti = 0; ti < numTasks; ++ti) {
        const auto& tk = tasks[ti];
        for (uint32_t k = 0; k < tk.slotCount; ++k) {
            const NodeId u = compute[tk.slotBegin + k];
            if (u < n) {
                ownerTask[u] = ti;
                localIdx[u] = k;
            }
        }
    }

    // Classify every node: Direct-candidate (matching shape.cpp pureCombinational D1-D5 check:
    // pure combinational members, no decodeFamilies, single Gate detector, wake >= minDirectProb)
    // vs EventDriven + structural signature.
    const bool hasGuide = model && model->sampleCount() > 0;
    std::vector<uint8_t> isDirectCand(n, 0);
    std::vector<uint8_t> isProtected(n, 0);
    std::vector<uint64_t> structSig(n, 0);
    for (NodeId u = 0; u < n; ++u) {
        const auto& nd = schedule.nodes[u];
        structSig[u] = mode_order_detail::computeStructuralEventSig(nd);
        const bool hasDecode = !nd.decodeFamilies.empty() || nd.decodeFamily.has_value();
        bool pureComb = !hasDecode && !nd.members.empty();
        bool hasCall = false;
        for (auto op : nd.members) {
            const auto k = graph.opKind(op);
            if (dialect::grhsim::isWriter(k) ||
                k == dialect::grh::op::registerWritePort ||
                k == dialect::grh::op::registerWriteArrayPort ||
                k == dialect::grh::op::latchWritePort ||
                k == dialect::grhsim::op::dpicCall || k == dialect::grhsim::op::systemTask ||
                k == dialect::grh::op::dpicCall || k == dialect::grh::op::systemTask ||
                k == dialect::grhsim::op::systemFunction || k == simplify::fixedPoint) {
                pureComb = false;
                if (k == dialect::grhsim::op::dpicCall || k == dialect::grhsim::op::systemTask ||
                    k == dialect::grh::op::dpicCall || k == dialect::grh::op::systemTask ||
                    k == dialect::grhsim::op::systemFunction)
                    hasCall = true;
            }
        }
        if (hasDecode || hasCall) {
            isProtected[u] = 1;
            continue;
        }
        if (hasGuide && pureComb &&
            nd.snEvent && nd.snEvent->kind == EventKind::Gate &&
            nd.snEvent->detectors.size() == 1) {
            const double wp = model->supernodeWakeProb(nd.members);
            if (wp >= minDirectProb) {
                isDirectCand[u] = 1;
                ++stats.directNodes;
            }
        }
    }

    // Collect exact intra-MTask directed edges in ONE global pass over all schedule dependencies.
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> taskEdges(numTasks);
    visitEdgesFn(graph, schedule, [](NodeId) { return true; }, [&](NodeId src, NodeId dst, std::size_t) {
        if (src >= n || dst >= n || src == dst) return;
        const uint32_t ts = ownerTask[src];
        if (ts == UINT32_MAX || ts != ownerTask[dst]) return;
        taskEdges[ts].emplace_back(localIdx[src], localIdx[dst]);
    });

    auto countByteMetrics = [&](const MTask& tk, const std::vector<NodeId>& seq,
                                std::size_t& fullDirectBytes, std::size_t& sigPairs) {
        const std::size_t m = seq.size();
        for (std::size_t k = 0; k < m;) {
            const std::size_t gSlot = tk.slotBegin + k;
            const std::size_t remInByte = 8 - (gSlot & 7u);
            const std::size_t len = std::min(remInByte, m - k);
            if (len == 8) {
                bool allDir = true;
                for (std::size_t j = 0; j < 8; ++j)
                    if (!isDirectCand[seq[k + j]]) { allDir = false; break; }
                if (allDir) ++fullDirectBytes;
            }
            for (std::size_t j = 0; j + 1 < len; ++j) {
                if (!isDirectCand[seq[k + j]] && !isDirectCand[seq[k + j + 1]] &&
                    structSig[seq[k + j]] == structSig[seq[k + j + 1]]) {
                    ++sigPairs;
                }
            }
            k += len;
        }
    };

    std::vector<NodeId> origSeq, newSeq;
    std::vector<uint32_t> indeg;
    std::vector<std::vector<uint32_t>> adj;
    std::vector<uint32_t> ready;

    for (uint32_t ti = 0; ti < numTasks; ++ti) {
        const auto& tk = tasks[ti];
        const std::size_t m = tk.slotCount;
        if (m <= 1) continue;
        ++stats.tasksProcessed;

        origSeq.assign(compute.begin() + static_cast<std::ptrdiff_t>(tk.slotBegin),
                       compute.begin() + static_cast<std::ptrdiff_t>(tk.slotBegin + m));

        std::size_t beforeDir = 0, beforeSig = 0;
        countByteMetrics(tk, origSeq, beforeDir, beforeSig);
        stats.fullDirectBytesBefore += beforeDir;
        stats.sigGroupedPairsBefore += beforeSig;

        if (m <= 2) {
            stats.fullDirectBytesAfter += beforeDir;
            stats.sigGroupedPairsAfter += beforeSig;
            continue;
        }

        // Preserve relative order among protected nodes (decodeFamilies / Call) to protect helper runs.
        auto& edges = taskEdges[ti];
        uint32_t prevProt = UINT32_MAX;
        for (uint32_t k = 0; k < m; ++k) {
            if (isProtected[origSeq[k]]) {
                if (prevProt != UINT32_MAX)
                    edges.emplace_back(prevProt, k);
                prevProt = k;
            }
        }

        // Deduplicate intra-task edges and build adjacency + indegrees.
        std::ranges::sort(edges);
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());

        indeg.assign(m, 0);
        adj.assign(m, {});
        for (const auto& [a, b] : edges) {
            if (a == b || a >= m || b >= m) continue;
            adj[a].push_back(b);
            ++indeg[b];
        }

        ready.clear();
        for (uint32_t k = 0; k < m; ++k)
            if (indeg[k] == 0) ready.push_back(k);

        newSeq.clear();
        newSeq.reserve(m);

        // Byte-aware Kahn emission: align full 8-slot All-Direct bytes and group identical
        // structural-signature EventDriven siblings inside each 8-slot physical dispatch byte.
        bool byteModeDirect = false;
        uint64_t byteActiveSig = 0;
        bool byteHasActiveSig = false;

        for (std::size_t emitted = 0; emitted < m; ++emitted) {
            if (ready.empty()) break;
            const std::size_t gSlot = tk.slotBegin + emitted;
            const std::size_t byteOff = gSlot & 7u;
            const std::size_t remInByte = std::min<std::size_t>(8 - byteOff, m - emitted);

            if (byteOff == 0) {
                byteModeDirect = false;
                byteHasActiveSig = false;
                // Count ready Direct candidates and largest identical-signature Event group.
                std::size_t nReadyDir = 0;
                for (uint32_t k : ready)
                    if (isDirectCand[origSeq[k]]) ++nReadyDir;
                if (nReadyDir >= remInByte && remInByte >= 4) {
                    byteModeDirect = true;
                } else {
                    // Find best ready non-Direct signature with >= 2 members (tie-break by min origRank).
                    std::unordered_map<uint64_t, std::pair<std::size_t, uint32_t>> sigCnt;
                    for (uint32_t k : ready) {
                        const NodeId u = origSeq[k];
                        if (isDirectCand[u] || isProtected[u]) continue;
                        const uint64_t sig = structSig[u];
                        const uint32_t rk = u < origRank.size() ? origRank[u] : static_cast<uint32_t>(u);
                        auto it = sigCnt.find(sig);
                        if (it == sigCnt.end()) sigCnt.emplace(sig, std::pair{std::size_t{1}, rk});
                        else {
                            ++it->second.first;
                            it->second.second = std::min(it->second.second, rk);
                        }
                    }
                    std::size_t bestCnt = 1;
                    uint32_t bestRk = UINT32_MAX;
                    for (const auto& [sig, info] : sigCnt) {
                        if (info.first > bestCnt || (info.first == bestCnt && info.second < bestRk)) {
                            bestCnt = info.first;
                            bestRk = info.second;
                            byteActiveSig = sig;
                            byteHasActiveSig = true;
                        }
                    }
                }
            }

            // Pick best ready local node according to current byte mode.
            std::size_t pickIdx = 0;
            int bestTier = -1;
            uint32_t bestRank = UINT32_MAX;
            for (std::size_t ri = 0; ri < ready.size(); ++ri) {
                const uint32_t k = ready[ri];
                const NodeId u = origSeq[k];
                const uint32_t rk = u < origRank.size() ? origRank[u] : static_cast<uint32_t>(u);
                int tier = 1;
                if (byteModeDirect) {
                    tier = isDirectCand[u] ? 4 : 1;
                } else if (byteHasActiveSig) {
                    if (!isDirectCand[u] && !isProtected[u] && structSig[u] == byteActiveSig)
                        tier = 4;
                    else if (!isDirectCand[u])
                        tier = 2;
                    else
                        tier = 1;
                } else {
                    tier = isDirectCand[u] ? 3 : 2;
                }
                if (tier > bestTier || (tier == bestTier && rk < bestRank)) {
                    bestTier = tier;
                    bestRank = rk;
                    pickIdx = ri;
                }
            }

            const uint32_t chosen = ready[pickIdx];
            ready[pickIdx] = ready.back();
            ready.pop_back();
            newSeq.push_back(origSeq[chosen]);

            for (uint32_t nxt : adj[chosen]) {
                if (--indeg[nxt] == 0)
                    ready.push_back(nxt);
            }
        }

        if (newSeq.size() == m) {
            std::size_t afterDir = 0, afterSig = 0;
            countByteMetrics(tk, newSeq, afterDir, afterSig);
            // Only commit reordering if it strictly improves Direct bytes or signature grouping!
            if (afterDir > beforeDir || (afterDir == beforeDir && afterSig > beforeSig)) {
                std::copy(newSeq.begin(), newSeq.end(),
                          compute.begin() + static_cast<std::ptrdiff_t>(tk.slotBegin));
                ++stats.tasksReordered;
                stats.fullDirectBytesAfter += afterDir;
                stats.sigGroupedPairsAfter += afterSig;
            } else {
                stats.fullDirectBytesAfter += beforeDir;
                stats.sigGroupedPairsAfter += beforeSig;
            }
        } else {
            stats.fullDirectBytesAfter += beforeDir;
            stats.sigGroupedPairsAfter += beforeSig;
        }
    }

    return stats;
}

} // namespace wolvrix::lib::transform::partition

#endif
