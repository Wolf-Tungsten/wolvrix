#include "transform/grhsim-progsynth/masked-pop-matrix.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"

#include "../grhsim-simplify/local-rules.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::progsynth {
namespace {

using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;

bool isTwoStateScalar(const Graph& graph, ValueId v) {
    if (!v) return false;
    const auto t = graph.valueLogicalType(v);
    return t.kind == ValueType::Logic && t.domain == LogicDomain::TwoState && t.shape.empty();
}

bool sameRegionIdx(std::span<const std::size_t> guards,
                   std::span<const std::size_t> epochs,
                   std::size_t a,
                   std::size_t b) {
    return (guards.empty() || guards[a] == guards[b]) &&
           (epochs.empty() || epochs[a] == epochs[b]);
}

bool operandAvailableBefore(const Graph& graph,
                            const partition::LocalNode& plan,
                            const std::unordered_set<ValueId, ValueIdHash>& boundaries,
                            const std::unordered_map<OperationId, std::size_t, OperationIdHash>& positions,
                            std::span<const std::size_t> guards,
                            ValueId v,
                            std::size_t beforeIdx) {
    if (!v) return false;
    const auto def = graph.valueDef(v);
    if (!def) return true;
    const auto it = positions.find(def);
    if (it == positions.end())
        return boundaries.contains(v) || graph.valueIsInput(v) || simplify::logicConstant(graph, v).has_value();
    if (it->second >= beforeIdx) return false;
    if (plan.members[it->second].omit && !simplify::logicConstant(graph, v)) return false;
    if (plan.guards && (plan.guards->deferred.contains(v) || plan.guards->sharedValues.contains(v))) {
        if (guards.empty() || guards[it->second] != guards[beforeIdx]) return false;
    }
    if (!guards.empty() && guards[it->second] != partition::noNode && guards[it->second] != guards[beforeIdx])
        return false;
    return true;
}

template <typename Fn>
void visitAllLocalOperands(const Graph& graph,
                           const partition::LocalNode& plan,
                           OperationId opId,
                           const partition::LocalMember& m,
                           Fn&& fn) {
    if (const auto* dp = plan.discretePopSum(m)) {
        for (const auto b : dp->bits) fn(plan.canonical(b));
        return;
    }
    if (const auto* sp = plan.smallPriority(m)) {
        for (const auto c : sp->conditions) fn(plan.canonical(c));
        fn(plan.canonical(sp->fallback));
        return;
    }
    if (const auto* oh = plan.ohToUInt(m)) {
        fn(plan.canonical(oh->source));
        return;
    }
    if (const auto* wb = plan.wideByteNonZero(m)) {
        fn(plan.canonical(wb->source));
        return;
    }
    if (const auto* ms = plan.matrixSimd(m)) {
        if (m.matrixSimdOutput == 0) {
            for (const auto sv : ms->sharedVals) fn(plan.canonical(sv));
            for (const auto mv : ms->matVals) fn(plan.canonical(mv));
        }
        if (m.matrixSimdOutput >= 0 &&
            static_cast<std::size_t>(m.matrixSimdOutput) < ms->colResiduals.size()) {
            for (const auto rv : ms->colResiduals[static_cast<std::size_t>(m.matrixSimdOutput)])
                fn(plan.canonical(rv));
        }
        return;
    }
    if (const auto* pm = plan.maskedPopMatrix(m)) {
        if ((m.maskedPopMatrixOutput & 0x100) != 0) {
            for (const auto sv : pm->selectors0) fn(plan.canonical(sv));
            for (const auto sv : pm->selectors1) fn(plan.canonical(sv));
            for (const auto dv : pm->dataVals) fn(plan.canonical(dv));
        }
        return;
    }
    if (const auto* rt = plan.reductionTile(m)) {
        for (const auto sv : rt->sels) fn(plan.canonical(sv));
        for (const auto dv : rt->dataVals) fn(plan.canonical(dv));
        for (const auto& pt : rt->packedTiles) {
            fn(plan.canonical(pt.selMask));
            for (const auto dv : pt.dataVals) fn(plan.canonical(dv));
        }
        for (const auto rv : rt->residuals) fn(plan.canonical(rv));
        return;
    }
    simplify::localOperands(graph, plan, opId, m, std::forward<Fn>(fn));
}

bool isUnguardedPopNode(const Graph& graph,
                        const partition::Node& node,
                        const partition::LocalNode& plan) {
    if (plan.guards && (!plan.guards->runs.empty() || !plan.guards->shared.empty() ||
                        !plan.guards->producers.empty()))
        return false;
    std::size_t activeOps = 0;
    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto k = graph.opKind(node.members[i]);
        if (k == sim::op::registerWriteArrayPort || k == sim::op::registerWriteArrayMaskPort)
            return false;
        if (!plan.members[i].omit) ++activeOps;
    }
    return activeOps <= 16384;
}

struct IndexedExpr {
    std::string_view prefix; // e.g. "grh_storage_0" or "grh_state_141[1]" or "frame.grh_locals_649"
    std::uint64_t index = 0;
};

std::optional<IndexedExpr> parseIndexedExpr(std::string_view expr) {
    while (!expr.empty() && expr.front() == ' ') expr.remove_prefix(1);
    while (!expr.empty() && expr.back() == ' ') expr.remove_suffix(1);
    if (expr.size() < 4 || expr.back() != ']') return std::nullopt;
    const auto open = expr.rfind('[');
    if (open == std::string_view::npos || open == 0) return std::nullopt;
    const auto idxStr = expr.substr(open + 1, expr.size() - open - 2);
    if (idxStr.empty()) return std::nullopt;
    std::uint64_t idx = 0;
    const auto parsed = std::from_chars(idxStr.data(), idxStr.data() + idxStr.size(), idx);
    if (parsed.ec != std::errc{} || parsed.ptr != idxStr.data() + idxStr.size())
        return std::nullopt;
    const auto prefix = expr.substr(0, open);
    // Reject arbitrary arithmetic/cast expressions; allow identifier / member / fixed outer index.
    for (const char ch : prefix) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '[' || ch == ']';
        if (!ok) return std::nullopt;
    }
    return IndexedExpr{prefix, idx};
}

} // namespace

void planLocalMaskedPopMatrix(
    const Graph& graph,
    const partition::Node& node,
    const std::unordered_set<ValueId, ValueIdHash>& boundaries,
    const std::unordered_map<OperationId, std::size_t, OperationIdHash>& positions,
    std::span<const std::size_t> guards,
    std::span<const std::size_t> epochs,
    const std::unordered_set<ValueId, ValueIdHash>& visible,
    const std::unordered_set<ValueId, ValueIdHash>& retainedDecoderValues,
    const std::unordered_set<OperationId, OperationIdHash>& decoderRows,
    partition::LocalNode& plan,
    partition::LocalStats& stats)
{
    if (core::detail::firrtlProvenanceEnabled()) return;
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_POP_MATRIX", true)) return;
    if (node.members.size() < 64 || positions.empty()) return;
    if (!isUnguardedPopNode(graph, node, plan)) return;

    // Build exact canonical user lists + pinned set for safe reverse-topo DCE.
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> canonUsers;
    std::unordered_set<std::uint32_t> pinned;
    for (std::size_t j = 0; j < node.members.size(); ++j) {
        const auto& m = plan.members[j];
        if (m.omit) continue;
        const bool special = m.hasProgSynth() || m.expression >= 0 || m.replacement.valid();
        visitAllLocalOperands(graph, plan, node.members[j], m, [&](ValueId opnd) {
            auto& u = canonUsers[opnd.index];
            if (u.empty() || u.back() != j) u.push_back(j);
            if (special) pinned.insert(opnd.index);
        });
    }

    auto canOmitPack = [&](std::size_t packIdx, std::size_t consumerIdx, ValueId packVal) -> bool {
        if (plan.members[packIdx].omit || plan.members[packIdx].hasProgSynth()) return false;
        const auto packOp = node.members[packIdx];
        if (decoderRows.contains(packOp)) return false;
        const auto crv = plan.canonical(packVal);
        if (visible.contains(packVal) || visible.contains(crv) ||
            boundaries.contains(packVal) || boundaries.contains(crv) ||
            retainedDecoderValues.contains(packVal) || retainedDecoderValues.contains(crv) ||
            pinned.contains(packVal.index) || pinned.contains(crv.index) ||
            graph.valueIsOutput(packVal) || graph.valueIsInout(packVal))
            return false;
        for (const auto& u : graph.valueUsers(packVal)) {
            if (!positions.contains(u.operation)) return false;
        }
        const auto it = canonUsers.find(crv.index);
        if (it == canonUsers.end()) return false;
        for (const auto uIdx : it->second) {
            if (uIdx != consumerIdx && !plan.members[uIdx].omit) return false;
        }
        return true;
    };

    struct RawTerm {
        std::size_t andIdx = 0;
        ValueId a;
        ValueId b;
    };
    struct PopCand {
        std::size_t popIdx = 0;
        std::size_t packIdx = 0;
        std::int32_t outWidth = 8;
        std::size_t regionGuard = partition::noNode;
        std::size_t regionEpoch = 0;
        std::vector<RawTerm> terms;
        std::vector<ValueId> sels;
        std::vector<ValueId> datas;
        std::vector<std::size_t> andIdxs;
    };

    std::vector<PopCand> cands;
    std::unordered_map<std::uint32_t, std::size_t> operandFreq;

    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto opId = node.members[i];
        const auto& m = plan.members[i];
        if (m.omit || m.replacement.valid() || m.expression >= 0 || m.hasProgSynth() ||
            decoderRows.contains(opId))
            continue;
        if (graph.opKind(opId) != sim::op::popcount) continue;
        const auto results = graph.opResults(opId);
        const auto args = graph.opOperands(opId);
        if (results.size() != 1 || args.size() != 1) continue;
        const auto outVal = results[0];
        if (!isTwoStateScalar(graph, outVal) || graph.valueSigned(outVal)) continue;
        const int outW = graph.valueWidth(outVal);
        if (outW < 1 || outW > 64) continue;

        const auto packedVal = plan.canonical(args[0]);
        const auto packDef = graph.valueDef(packedVal);
        if (!packDef || graph.opKind(packDef) != sim::op::bitpack) continue;
        const auto pIt = positions.find(packDef);
        if (pIt == positions.end() || pIt->second >= i || !sameRegionIdx(guards, epochs, pIt->second, i))
            continue;
        const std::size_t packIdx = pIt->second;
        if (plan.members[packIdx].omit || plan.members[packIdx].replacement.valid() ||
            plan.members[packIdx].expression >= 0 || plan.members[packIdx].hasProgSynth())
            continue;

        const auto packArgs = graph.opOperands(packDef);
        // uint8_t accumulator is exact without overflow for K <= 255.
        if (packArgs.size() < 8 || packArgs.size() > 255) continue;
        if (!canOmitPack(packIdx, i, packedVal)) continue;

        PopCand pc;
        pc.popIdx = i;
        pc.packIdx = packIdx;
        pc.outWidth = outW;
        pc.regionGuard = guards.empty() ? partition::noNode : guards[i];
        pc.regionEpoch = epochs.empty() ? 0 : epochs[i];
        pc.terms.reserve(packArgs.size());

        bool ok = true;
        for (const auto ba : packArgs) {
            const auto cb = plan.canonical(ba);
            const auto aDef = graph.valueDef(cb);
            if (!aDef || graph.opKind(aDef) != op::bitAnd) { ok = false; break; }
            const auto aIt = positions.find(aDef);
            if (aIt == positions.end() || aIt->second >= i || !sameRegionIdx(guards, epochs, aIt->second, i)) {
                ok = false;
                break;
            }
            const auto& am = plan.members[aIt->second];
            if (am.omit || am.replacement.valid() || am.expression >= 0 || am.hasProgSynth() ||
                decoderRows.contains(aDef)) {
                ok = false;
                break;
            }
            const auto andArgs = graph.opOperands(aDef);
            if (andArgs.size() != 2) { ok = false; break; }
            const auto v0 = plan.canonical(andArgs[0]);
            const auto v1 = plan.canonical(andArgs[1]);
            if (!isTwoStateScalar(graph, v0) || graph.valueWidth(v0) != 1 ||
                !isTwoStateScalar(graph, v1) || graph.valueWidth(v1) != 1) {
                ok = false;
                break;
            }
            pc.terms.push_back({aIt->second, v0, v1});
        }
        if (!ok) continue;

        for (const auto& t : pc.terms) {
            ++operandFreq[t.a.index];
            ++operandFreq[t.b.index];
        }
        cands.push_back(std::move(pc));
    }

    if (cands.size() < 8) return;

    // Orient each bitAnd(a, b) so the higher-frequency operand is the shared selector,
    // then sort pairs canonically by selector ValueId.index (popcount is commutative!).
    using SelKey = std::tuple<std::size_t, std::size_t, std::vector<std::uint32_t>>;
    std::map<SelKey, std::vector<std::size_t>> selGroups;

    for (std::size_t ci = 0; ci < cands.size(); ++ci) {
        auto& pc = cands[ci];
        struct Oriented {
            ValueId sel;
            ValueId data;
            std::size_t andIdx;
        };
        std::vector<Oriented> oriented;
        oriented.reserve(pc.terms.size());
        for (const auto& t : pc.terms) {
            const std::size_t fa = operandFreq[t.a.index];
            const std::size_t fb = operandFreq[t.b.index];
            if (fa > fb || (fa == fb && t.a.index <= t.b.index))
                oriented.push_back({t.a, t.b, t.andIdx});
            else
                oriented.push_back({t.b, t.a, t.andIdx});
        }
        std::stable_sort(oriented.begin(), oriented.end(), [](const Oriented& x, const Oriented& y) {
            if (x.sel.index != y.sel.index) return x.sel.index < y.sel.index;
            return x.data.index < y.data.index;
        });
        std::vector<std::uint32_t> selIds;
        selIds.reserve(oriented.size());
        pc.sels.reserve(oriented.size());
        pc.datas.reserve(oriented.size());
        pc.andIdxs.reserve(oriented.size());
        for (const auto& o : oriented) {
            selIds.push_back(o.sel.index);
            pc.sels.push_back(o.sel);
            pc.datas.push_back(o.data);
            pc.andIdxs.push_back(o.andIdx);
        }
        selGroups[{pc.regionGuard, pc.regionEpoch, std::move(selIds)}].push_back(ci);
    }

    // Track committed candidates and interior ops for strict reverse-topological DCE.
    std::vector<bool> candUsed(cands.size(), false);
    std::unordered_set<std::size_t> committedPopSet;
    std::vector<std::size_t> dceCandidates;

    auto commitGroup = [&](bool interleave2,
                           const std::vector<ValueId>& sels0,
                           const std::vector<ValueId>& sels1,
                           const std::vector<std::size_t>& orderedCandIdxs,
                           const std::vector<std::size_t>& dataSourceCandIdxs) -> bool {
        const std::size_t K = sels0.size();
        const std::size_t M = orderedCandIdxs.size();
        const std::size_t dataCols = dataSourceCandIdxs.size();
        if (K < 8 || K > 255 || M < 8 || M > 64) return false;
        if (interleave2 && (M % 2 != 0 || dataCols != M / 2 || sels1.size() != K)) return false;
        if (!interleave2 && dataCols != M) return false;

        std::size_t minPopIdx = node.members.size();
        std::size_t firstSlot = 0;
        for (std::size_t slot = 0; slot < M; ++slot) {
            const auto pIdx = cands[orderedCandIdxs[slot]].popIdx;
            if (pIdx < minPopIdx) {
                minPopIdx = pIdx;
                firstSlot = slot;
            }
        }

        // Verify ALL selectors and data inputs are available BEFORE `minPopIdx`.
        for (const auto sv : sels0) {
            if (!operandAvailableBefore(graph, plan, boundaries, positions, guards, sv, minPopIdx))
                return false;
        }
        for (const auto sv : sels1) {
            if (!operandAvailableBefore(graph, plan, boundaries, positions, guards, sv, minPopIdx))
                return false;
        }
        for (const auto ci : dataSourceCandIdxs) {
            for (const auto dv : cands[ci].datas) {
                if (!operandAvailableBefore(graph, plan, boundaries, positions, guards, dv, minPopIdx))
                    return false;
            }
        }

        const auto pmId = static_cast<std::int32_t>(plan.maskedPopMatrices.size());
        partition::LocalMaskedPopMatrix pm;
        pm.numTerms = static_cast<std::uint32_t>(K);
        pm.numOutputs = static_cast<std::uint32_t>(M);
        pm.interleave2 = interleave2;
        pm.selectors0 = sels0;
        pm.selectors1 = sels1;
        pm.dataVals.resize(K * dataCols);
        for (std::size_t c = 0; c < dataCols; ++c) {
            const auto& dc = cands[dataSourceCandIdxs[c]];
            for (std::size_t r = 0; r < K; ++r) {
                pm.dataVals[r * dataCols + c] = dc.datas[r];
                pinned.insert(dc.datas[r].index);
            }
        }
        for (const auto sv : sels0) pinned.insert(sv.index);
        for (const auto sv : sels1) pinned.insert(sv.index);

        pm.outputWidths.reserve(M);
        for (std::size_t slot = 0; slot < M; ++slot) {
            const std::size_t ci = orderedCandIdxs[slot];
            const auto& pc = cands[ci];
            candUsed[ci] = true;
            committedPopSet.insert(pc.popIdx);
            pm.outputWidths.push_back(pc.outWidth);
            auto& rm = plan.members[pc.popIdx];
            rm.maskedPopMatrix = pmId;
            rm.maskedPopMatrixOutput = static_cast<std::int32_t>(slot) | (slot == firstSlot ? 0x100 : 0);
            rm.expressionWidth = pc.outWidth;
            dceCandidates.push_back(pc.packIdx);
            for (const auto aIdx : pc.andIdxs) dceCandidates.push_back(aIdx);
        }

        plan.maskedPopMatrices.push_back(std::move(pm));
        ++stats.maskedPopMatrices;
        stats.maskedPopMatrixOutputs += M;
        return true;
    };

    // Pass 1: Detect Interleave-2 pairs (e.g., 64T 117936/117940) where two selector
    // groups share the EXACT same K * H data column vectors!
    std::vector<const std::pair<const SelKey, std::vector<std::size_t>>*> groupVec;
    groupVec.reserve(selGroups.size());
    for (const auto& entry : selGroups) {
        if (entry.second.size() >= 4) groupVec.push_back(&entry);
    }

    for (std::size_t g0 = 0; g0 < groupVec.size(); ++g0) {
        const auto& [key0, idxs0] = *groupVec[g0];
        const std::size_t K = std::get<2>(key0).size();
        // Build map from data vector -> unused candidate index in group 0.
        std::map<std::vector<std::uint32_t>, std::size_t> dataToCand0;
        for (const auto ci : idxs0) {
            if (candUsed[ci]) continue;
            std::vector<std::uint32_t> dk;
            dk.reserve(K);
            for (const auto dv : cands[ci].datas) dk.push_back(dv.index);
            dataToCand0.try_emplace(std::move(dk), ci);
        }
        if (dataToCand0.size() < 4) continue;

        for (std::size_t g1 = g0 + 1; g1 < groupVec.size(); ++g1) {
            const auto& [key1, idxs1] = *groupVec[g1];
            if (std::get<0>(key0) != std::get<0>(key1) ||
                std::get<1>(key0) != std::get<1>(key1) ||
                std::get<2>(key1).size() != K)
                continue;

            std::vector<std::pair<std::size_t, std::size_t>> matchedPairs;
            for (const auto ci1 : idxs1) {
                if (candUsed[ci1]) continue;
                std::vector<std::uint32_t> dk;
                dk.reserve(K);
                for (const auto dv : cands[ci1].datas) dk.push_back(dv.index);
                if (const auto it = dataToCand0.find(dk); it != dataToCand0.end() && !candUsed[it->second]) {
                    matchedPairs.emplace_back(it->second, ci1);
                }
            }
            if (matchedPairs.size() < 4) continue;

            // Sort pairs by ascending popIdx of the first element to preserve memory order.
            std::sort(matchedPairs.begin(), matchedPairs.end(), [&](const auto& a, const auto& b) {
                return cands[a.first].popIdx < cands[b.first].popIdx;
            });

            const auto& sels0 = cands[matchedPairs.front().first].sels;
            const auto& sels1 = cands[matchedPairs.front().second].sels;
            for (std::size_t off = 0; off < matchedPairs.size(); off += 32) {
                const std::size_t chunkPairs = std::min<std::size_t>(32, matchedPairs.size() - off);
                if (chunkPairs < 4) break;
                std::vector<std::size_t> interleaved;
                std::vector<std::size_t> dataCols;
                interleaved.reserve(chunkPairs * 2);
                dataCols.reserve(chunkPairs);
                for (std::size_t p = 0; p < chunkPairs; ++p) {
                    interleaved.push_back(matchedPairs[off + p].first);
                    interleaved.push_back(matchedPairs[off + p].second);
                    dataCols.push_back(matchedPairs[off + p].first);
                }
                commitGroup(true, sels0, sels1, interleaved, dataCols);
            }
        }
    }

    // Pass 2: Commit remaining Stride-1 groups (M >= 8, chunked in <= 64 outputs).
    for (const auto* entryPtr : groupVec) {
        std::vector<std::size_t> rem;
        for (const auto ci : entryPtr->second) {
            if (!candUsed[ci]) rem.push_back(ci);
        }
        if (rem.size() < 8) continue;
        std::sort(rem.begin(), rem.end(), [&](std::size_t a, std::size_t b) {
            return cands[a].popIdx < cands[b].popIdx;
        });
        const auto& sels0 = cands[rem.front()].sels;
        const std::vector<ValueId> emptySels;
        for (std::size_t off = 0; off < rem.size(); off += 64) {
            const std::size_t cnt = std::min<std::size_t>(64, rem.size() - off);
            if (cnt < 8) break;
            std::vector<std::size_t> chunk(rem.begin() + static_cast<std::ptrdiff_t>(off),
                                           rem.begin() + static_cast<std::ptrdiff_t>(off + cnt));
            commitGroup(false, sels0, emptySels, chunk, chunk);
        }
    }

    if (dceCandidates.empty()) return;

    // Strict reverse-topological descending-index DCE of omitted bitpack & bitAnd ops.
    std::sort(dceCandidates.begin(), dceCandidates.end(), std::greater<std::size_t>{});
    dceCandidates.erase(std::unique(dceCandidates.begin(), dceCandidates.end()), dceCandidates.end());
    for (const auto mi : dceCandidates) {
        if (plan.members[mi].omit || plan.members[mi].hasProgSynth()) continue;
        const auto opId = node.members[mi];
        const auto mRes = graph.opResults(opId);
        if (mRes.size() != 1) continue;
        const auto rv = mRes[0];
        const auto crv = plan.canonical(rv);
        if (visible.contains(rv) || visible.contains(crv) ||
            boundaries.contains(rv) || boundaries.contains(crv) ||
            retainedDecoderValues.contains(rv) || retainedDecoderValues.contains(crv) ||
            pinned.contains(rv.index) || pinned.contains(crv.index) ||
            decoderRows.contains(opId) || graph.valueIsOutput(rv) || graph.valueIsInout(rv))
            continue;
        bool hasExt = false;
        for (const auto& u : graph.valueUsers(rv)) {
            if (!positions.contains(u.operation)) { hasExt = true; break; }
        }
        if (hasExt) continue;
        bool allDead = true;
        if (const auto uIt = canonUsers.find(crv.index); uIt != canonUsers.end()) {
            for (const auto uIdx : uIt->second) {
                if (!plan.members[uIdx].omit && !committedPopSet.contains(uIdx)) {
                    allDead = false;
                    break;
                }
            }
        }
        if (!allDead) continue;
        plan.members[mi].omit = true;
        plan.members[mi].expression = -1;
    }
}

std::string emitMaskedPopMatrix(
    std::uint32_t id,
    const partition::LocalMaskedPopMatrix& pm,
    std::span<const std::string> sel0Exprs,
    std::span<const std::string> sel1Exprs,
    std::span<const std::string> dataExprs)
{
    const std::size_t K = pm.numTerms;
    const std::size_t M = pm.numOutputs;
    const std::size_t dataCols = pm.interleave2 ? (M / 2) : M;
    const std::string outArr = "grh_ps_popm_" + std::to_string(id);

    // Check if EVERY row r in [0, K) is contiguous stride-1: `prefix_r[base_r + c]` for c in [0, dataCols).
    struct ContigRow {
        std::string_view prefix;
        std::uint64_t base = 0;
    };
    std::vector<ContigRow> contigRows;
    contigRows.reserve(K);
    bool allContig = (dataExprs.size() == K * dataCols && dataCols > 0);
    for (std::size_t r = 0; allContig && r < K; ++r) {
        const auto first = parseIndexedExpr(dataExprs[r * dataCols]);
        if (!first) { allContig = false; break; }
        for (std::size_t c = 1; c < dataCols; ++c) {
            const auto cur = parseIndexedExpr(dataExprs[r * dataCols + c]);
            if (!cur || cur->prefix != first->prefix || cur->index != first->index + c) {
                allContig = false;
                break;
            }
        }
        if (allContig) contigRows.push_back({first->prefix, first->index});
    }

    std::string code = "alignas(64) std::uint8_t " + outArr + "[" + std::to_string(M) + "];\n{\n";

    if (allContig && !pm.interleave2) {
        // Phase-4 Out-of-Line AVX-512 call: ZERO `_mm512_` in model TUs (`-mno-avx512f` clean!),
        // dispatches to `grh_progsynth_popm_s1_u8` compiled ONCE in `<stem>_runtime.cpp`!
        code += "const std::uint8_t* const grh_rp[" + std::to_string(K) + "] = {";
        for (std::size_t r = 0; r < K; ++r) {
            if (r) code += ",";
            code += "&" + std::string(contigRows[r].prefix) + "[" + std::to_string(contigRows[r].base) + "]";
        }
        code += "};\nconst std::uint8_t grh_sel[" + std::to_string(K) + "] = {";
        for (std::size_t r = 0; r < K; ++r) {
            if (r) code += ",";
            code += "static_cast<std::uint8_t>(" + sel0Exprs[r] + ")";
        }
        code += "};\ngrh_progsynth_popm_s1_u8(grh_rp, grh_sel, " + outArr + ", " +
                std::to_string(K) + "U, " + std::to_string(M) + "U);\n}\n";
        return code;
    }

    if (allContig && pm.interleave2) {
        // Phase-4 Out-of-Line Interleave-2 AVX-512 call: ZERO `_mm512_` in model TUs!
        code += "const std::uint8_t* const grh_rp[" + std::to_string(K) + "] = {";
        for (std::size_t r = 0; r < K; ++r) {
            if (r) code += ",";
            code += "&" + std::string(contigRows[r].prefix) + "[" + std::to_string(contigRows[r].base) + "]";
        }
        code += "};\nconst std::uint8_t grh_s0[" + std::to_string(K) + "] = {";
        for (std::size_t r = 0; r < K; ++r) {
            if (r) code += ",";
            code += "static_cast<std::uint8_t>(" + sel0Exprs[r] + ")";
        }
        code += "};\nconst std::uint8_t grh_s1[" + std::to_string(K) + "] = {";
        for (std::size_t r = 0; r < K; ++r) {
            if (r) code += ",";
            code += "static_cast<std::uint8_t>(" + sel1Exprs[r] + ")";
        }
        code += "};\ngrh_progsynth_popm_i2_u8(grh_rp, grh_s0, grh_s1, " + outArr + ", " +
                std::to_string(K) + "U, " + std::to_string(dataCols) + "U);\n}\n";
        return code;
    }

    // Non-contiguous fallback: exact portable row-wise accumulation (still avoids bitpack + popcount!).
    code += "for (std::size_t grh_c = 0; grh_c < " + std::to_string(M) + "; ++grh_c) " + outArr + "[grh_c] = 0;\n";
    for (std::size_t r = 0; r < K; ++r) {
        if (!pm.interleave2) {
            code += "if ((static_cast<std::uint32_t>(" + sel0Exprs[r] + ") & 1U) != 0U) {\n";
            for (std::size_t c = 0; c < M; ++c) {
                code += outArr + "[" + std::to_string(c) + "] = static_cast<std::uint8_t>(" +
                        outArr + "[" + std::to_string(c) + "] + (static_cast<std::uint32_t>(" +
                        dataExprs[r * M + c] + ") & 1U));\n";
            }
            code += "}\n";
        } else {
            code += "{\nconst std::uint8_t grh_s0 = static_cast<std::uint8_t>(static_cast<std::uint32_t>(" +
                    sel0Exprs[r] + ") & 1U);\n"
                    "const std::uint8_t grh_s1 = static_cast<std::uint8_t>(static_cast<std::uint32_t>(" +
                    sel1Exprs[r] + ") & 1U);\n"
                    "if ((grh_s0 | grh_s1) != 0U) {\n";
            for (std::size_t c = 0; c < dataCols; ++c) {
                const std::string db = "(static_cast<std::uint32_t>(" + dataExprs[r * dataCols + c] + ") & 1U)";
                code += outArr + "[" + std::to_string(c * 2) + "] = static_cast<std::uint8_t>(" +
                        outArr + "[" + std::to_string(c * 2) + "] + (" + db + " & grh_s0));\n";
                code += outArr + "[" + std::to_string(c * 2 + 1) + "] = static_cast<std::uint8_t>(" +
                        outArr + "[" + std::to_string(c * 2 + 1) + "] + (" + db + " & grh_s1));\n";
            }
            code += "}\n}\n";
        }
    }
    code += "}\n";
    return code;
}

} // namespace wolvrix::lib::transform::progsynth
