#include "transform/grhsim-progsynth/local-synth.hpp"
#include "transform/grhsim-progsynth/cost-model.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"

#include "../grhsim-simplify/local-rules.hpp"
#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <climits>
#include <map>
#include <optional>
#include <string>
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

bool isZeroLit(const Graph& graph, ValueId v) {
    const auto c = simplify::logicConstant(graph, v);
    return c.has_value() && !c->hasUnknown() && static_cast<bool>(*c == 0);
}

// Visit EVERY canonicalized operand of member `j`, including any previously
// committed ProgSynth local structs (prevents DCE from omitting live inputs).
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

bool isSingleSegmentUnguarded(const Graph& graph,
                              const partition::Node& node,
                              const partition::LocalNode& plan,
                              std::size_t maxActiveOps) {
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
    return activeOps <= maxActiveOps;
}

} // namespace

// =============================================================================
// P2.1b: LocalDiscretePopSum & LocalSmallPriority
// =============================================================================
void planLocalDiscreteIdioms(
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
    const bool enablePop = progsynthEnvEnabled("GRHSIM_PROGSYNTH_DISCRETE_POP", true);
    const bool enableSmallCtz = progsynthEnvEnabled("GRHSIM_PROGSYNTH_SMALL_CTZ", true);
    if ((!enablePop && !enableSmallCtz) || positions.empty()) return;

    const Zen4KernelCostModel costModel;

    // Build exact canonical user counts across all live members in this node.
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> canonUsers;
    for (std::size_t j = 0; j < node.members.size(); ++j) {
        const auto& m = plan.members[j];
        if (m.omit) continue;
        visitAllLocalOperands(graph, plan, node.members[j], m, [&](ValueId opnd) {
            auto& u = canonUsers[opnd.index];
            if (u.empty() || u.back() != j) u.push_back(j);
        });
    }

    auto canOmitProducer = [&](std::size_t prodIdx, std::size_t consumerIdx, ValueId prodVal) -> bool {
        if (plan.members[prodIdx].omit || plan.members[prodIdx].hasProgSynth()) return false;
        const auto prodOp = node.members[prodIdx];
        if (decoderRows.contains(prodOp)) return false;
        const auto crv = plan.canonical(prodVal);
        if (visible.contains(prodVal) || visible.contains(crv) ||
            boundaries.contains(prodVal) || boundaries.contains(crv) ||
            retainedDecoderValues.contains(prodVal) || retainedDecoderValues.contains(crv) ||
            graph.valueIsOutput(prodVal) || graph.valueIsInout(prodVal))
            return false;
        for (const auto& u : graph.valueUsers(prodVal)) {
            if (!positions.contains(u.operation)) return false;
        }
        const auto it = canonUsers.find(crv.index);
        if (it == canonUsers.end()) return false;
        for (const auto uIdx : it->second) {
            if (uIdx != consumerIdx && !plan.members[uIdx].omit) return false;
        }
        return true;
    };

    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto opId = node.members[i];
        auto& m = plan.members[i];
        if (m.omit || m.replacement.valid() || m.expression >= 0 || m.hasProgSynth() || decoderRows.contains(opId))
            continue;
        const auto kind = graph.opKind(opId);
        if (kind != sim::op::popcount && kind != sim::op::ctz) continue;

        const auto results = graph.opResults(opId);
        const auto args = graph.opOperands(opId);
        if (results.size() != 1 || args.empty()) continue;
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
        if (packArgs.size() < 2 || packArgs.size() > 64) continue;

        // Require all bitpack operands to be 1-bit two-state scalars available before `i`.
        std::vector<ValueId> bits;
        bits.reserve(packArgs.size());
        bool all1b = true;
        for (const auto ba : packArgs) {
            const auto cb = plan.canonical(ba);
            if (!isTwoStateScalar(graph, cb) || graph.valueWidth(cb) != 1 ||
                !operandAvailableBefore(graph, plan, boundaries, positions, guards, cb, i)) {
                all1b = false;
                break;
            }
            bits.push_back(cb);
        }
        if (!all1b) continue;

        // Must be able to omit the bitpack op (otherwise we'd still pay bitpack cost!).
        if (!canOmitProducer(packIdx, i, packedVal)) continue;

        if (kind == sim::op::popcount) {
            if (!enablePop || !costModel.shouldLowerDiscretePopToSum(bits.size())) continue;
            partition::LocalDiscretePopSum dp;
            dp.bits = std::move(bits);
            dp.resultWidth = outW;
            m.discretePopSum = static_cast<std::int32_t>(plan.discretePopSums.size());
            m.expressionWidth = outW;
            plan.discretePopSums.push_back(std::move(dp));
            plan.members[packIdx].omit = true;
            ++stats.discretePopSums;
        } else if (kind == sim::op::ctz && args.size() == 2) {
            if (!enableSmallCtz || costModel.shouldPackDiscreteCtz(bits.size())) continue;
            const auto fb = plan.canonical(args[1]);
            if (!isTwoStateScalar(graph, fb) ||
                !operandAvailableBefore(graph, plan, boundaries, positions, guards, fb, i))
                continue;
            partition::LocalSmallPriority sp;
            sp.conditions = std::move(bits);
            sp.fallback = fb;
            sp.resultWidth = outW;
            m.smallPriority = static_cast<std::int32_t>(plan.smallPriorities.size());
            m.expressionWidth = outW;
            plan.smallPriorities.push_back(std::move(sp));
            plan.members[packIdx].omit = true;
            ++stats.smallPriorities;
        }
    }
}

// =============================================================================
// P2.1c: LocalOhToUInt (Chisel OHToUInt binary-fold -> blsr+tzcnt + exact fallback)
//   Works in BOTH unsegmented and segmented nodes (zero cross-statement locals!).
//   Directly collapses 238 instances in #1 heaviest 64T CP task compute_node_23962!
// =============================================================================
void planLocalOhToUInt(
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
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_OHTOUINT", true)) return;
    if (node.members.size() < 12 || positions.empty()) return;

    // Build exact canonical user lists across all live members for safe reverse-topo DCE.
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

    auto sliceOf = [&](ValueId v, std::size_t rootIdx, ValueId& srcOut, int64_t& loOut, int64_t& hiOut,
                       std::size_t& defIdxOut) -> bool {
        const auto cv = plan.canonical(v);
        const auto d = graph.valueDef(cv);
        if (!d) return false;
        const auto k = graph.opKind(d);
        if (k != op::sliceStatic && k != op::sliceDynamic) return false;
        const auto it = positions.find(d);
        if (it == positions.end() || it->second >= rootIdx || !sameRegionIdx(guards, epochs, it->second, rootIdx))
            return false;
        if (k == op::sliceStatic) {
            const auto s = readAttribute<int64_t>(graph, d, "sliceStart");
            const auto e = readAttribute<int64_t>(graph, d, "sliceEnd");
            if (!s || !e || *s < 0 || *e < *s) return false;
            srcOut = plan.canonical(graph.opOperands(d).front());
            loOut = *s;
            hiOut = *e;
            defIdxOut = it->second;
            return true;
        }
        // sliceDynamic(src, constOffset) with constant sliceWidth
        const auto args = graph.opOperands(d);
        if (args.size() != 2) return false;
        const auto offBits = simplify::logicConstant(graph, args[1]);
        if (!offBits || offBits->hasUnknown() || offBits->getBitWidth() > 64) return false;
        const auto off = offBits->as<std::uint64_t>();
        const int resW = graph.valueWidth(cv);
        if (!off || resW <= 0) return false;
        srcOut = plan.canonical(args[0]);
        loOut = static_cast<int64_t>(*off);
        hiOut = loOut + resW - 1;
        defIdxOut = it->second;
        return true;
    };

    auto nonzeroArg = [&](ValueId v, std::size_t rootIdx, ValueId& argOut, std::size_t& defIdxOut) -> bool {
        const auto cv = plan.canonical(v);
        const auto d = graph.valueDef(cv);
        if (!d) return false;
        const auto it = positions.find(d);
        if (it == positions.end() || it->second >= rootIdx || !sameRegionIdx(guards, epochs, it->second, rootIdx))
            return false;
        const auto k = graph.opKind(d);
        const auto args = graph.opOperands(d);
        if (k == op::ne && args.size() == 2) {
            if (isZeroLit(graph, args[1])) { argOut = plan.canonical(args[0]); defIdxOut = it->second; return true; }
            if (isZeroLit(graph, args[0])) { argOut = plan.canonical(args[1]); defIdxOut = it->second; return true; }
        } else if (k == op::reduceOr && args.size() == 1) {
            argOut = plan.canonical(args[0]);
            defIdxOut = it->second;
            return true;
        }
        return false;
    };

    // Flatten concat tree MSB-first into 1-bit leaves (`bits[0]` = LSB, `bits[K-1]` = MSB).
    auto flattenConcatBits = [&](ValueId rootVal, std::size_t rootIdx,
                                 std::vector<ValueId>& bitsLsbFirst,
                                 std::vector<std::size_t>& interior) -> bool {
        std::vector<ValueId> msbBits;
        auto rec = [&](auto& self, ValueId v, unsigned depth) -> bool {
            if (!depth || msbBits.size() > 6) return false;
            const auto cv = plan.canonical(v);
            if (!isTwoStateScalar(graph, cv) || graph.valueSigned(cv)) return false;
            if (graph.valueWidth(cv) == 1) {
                msbBits.push_back(cv);
                return true;
            }
            const auto d = graph.valueDef(cv);
            if (!d || graph.opKind(d) != op::concat) return false;
            const auto it = positions.find(d);
            if (it == positions.end() || it->second > rootIdx || !sameRegionIdx(guards, epochs, it->second, rootIdx))
                return false;
            if (it->second != rootIdx) {
                const auto& dm = plan.members[it->second];
                if (dm.omit || dm.hasProgSynth() || decoderRows.contains(d)) return false;
                interior.push_back(it->second);
            }
            for (const auto a : graph.opOperands(d)) {
                if (!self(self, a, depth - 1)) return false;
            }
            return true;
        };
        if (!rec(rec, rootVal, 8)) return false;
        if (msbBits.size() < 3 || msbBits.size() > 6) return false;
        bitsLsbFirst.assign(msbBits.rbegin(), msbBits.rend());
        return true;
    };

    for (std::size_t idx = node.members.size(); idx-- > 0;) {
        const auto rootOp = node.members[idx];
        auto& rm = plan.members[idx];
        if (rm.omit || rm.replacement.valid() || rm.expression >= 0 || rm.hasProgSynth() ||
            decoderRows.contains(rootOp))
            continue;
        if (graph.opKind(rootOp) != op::concat) continue;
        const auto res = graph.opResults(rootOp);
        if (res.size() != 1) continue;
        const auto rootVal = res[0];
        if (!isTwoStateScalar(graph, rootVal) || graph.valueSigned(rootVal)) continue;
        const int K = graph.valueWidth(rootVal);
        if (K < 3 || K > 6) continue;

        // Skip interior concat feeding another same-region concat (only match top-level K-bit result).
        bool feedsConcat = false;
        for (const auto& u : graph.valueUsers(rootVal)) {
            if (graph.opKind(u.operation) != op::concat) continue;
            const auto uIt = positions.find(u.operation);
            if (uIt != positions.end() && !plan.members[uIt->second].omit && sameRegionIdx(guards, epochs, uIt->second, idx)) {
                feedsConcat = true;
                break;
            }
        }
        if (feedsConcat) continue;

        std::vector<ValueId> bits; // bits[0] = LSB .. bits[K-1] = MSB
        std::vector<std::size_t> interior;
        if (!flattenConcatBits(rootVal, idx, bits, interior) || static_cast<int>(bits.size()) != K)
            continue;

        // Level 0: bits[0] == sliceStatic(fold2, 1, 1) where fold2 has width 2.
        ValueId curFold{};
        int64_t lo0 = 0, hi0 = 0;
        std::size_t b0Def = 0;
        if (!sliceOf(bits[0], idx, curFold, lo0, hi0, b0Def) || lo0 != 1 || hi0 != 1)
            continue;
        if (!isTwoStateScalar(graph, curFold) || graph.valueWidth(curFold) != 2) continue;
        interior.push_back(b0Def);

        // Climb levels j = 1 .. K-1:
        //   curFold (width 2^j) == bitOr(hiPart, loPart)
        //   hiPart == sliceStatic(nextFold, 2^j .. W_next-1)
        //   loPart == sliceStatic(nextFold, 0 .. 2^j - 1)
        //   bits[j] == nonzero(hiPart)   (or hiPart itself when width(hiPart)==1!)
        bool ok = true;
        for (int j = 1; j < K; ++j) {
            const int half = 1 << j;
            const auto fDef = graph.valueDef(curFold);
            if (!fDef || graph.opKind(fDef) != op::bitOr || graph.opOperands(fDef).size() != 2) {
                ok = false;
                break;
            }
            const auto fIt = positions.find(fDef);
            if (fIt == positions.end() || fIt->second >= idx || !sameRegionIdx(guards, epochs, fIt->second, idx) ||
                plan.members[fIt->second].omit || plan.members[fIt->second].hasProgSynth()) {
                ok = false;
                break;
            }
            interior.push_back(fIt->second);

            // Identify hiPart from bits[j] = nonzero(hiPart) (or direct 1-bit hiPart if non-pow2 top).
            ValueId hiPart{};
            std::size_t nzDef = 0;
            if (nonzeroArg(bits[j], idx, hiPart, nzDef)) {
                interior.push_back(nzDef);
            } else {
                hiPart = bits[j];
            }

            const auto orArgs = graph.opOperands(fDef);
            const auto a0 = plan.canonical(orArgs[0]);
            const auto a1 = plan.canonical(orArgs[1]);
            ValueId loPart{};
            // Note: on non-power-of-2 top level, hiPart may be zero-extended via concat(0, hiPart) before bitOr!
            auto unwrapZext = [&](ValueId v, std::size_t& zIdx) -> ValueId {
                const auto d = graph.valueDef(v);
                if (d && graph.opKind(d) == op::concat && graph.opOperands(d).size() == 2 &&
                    isZeroLit(graph, graph.opOperands(d)[0])) {
                    const auto it = positions.find(d);
                    if (it != positions.end() && it->second < idx && sameRegionIdx(guards, epochs, it->second, idx)) {
                        zIdx = it->second;
                        return plan.canonical(graph.opOperands(d)[1]);
                    }
                }
                return v;
            };
            std::size_t z0 = partition::noNode, z1 = partition::noNode;
            const auto u0 = unwrapZext(a0, z0);
            const auto u1 = unwrapZext(a1, z1);
            if (u0 == hiPart) {
                loPart = a1;
                if (z0 != partition::noNode) interior.push_back(z0);
            } else if (u1 == hiPart) {
                loPart = a0;
                if (z1 != partition::noNode) interior.push_back(z1);
            } else {
                ok = false;
                break;
            }

            ValueId hiSrc{}, loSrc{};
            int64_t hiLo = 0, hiHi = 0, loLo = 0, loHi = 0;
            std::size_t hiDef = 0, loDef = 0;
            if (!sliceOf(hiPart, idx, hiSrc, hiLo, hiHi, hiDef) ||
                !sliceOf(loPart, idx, loSrc, loLo, loHi, loDef)) {
                ok = false;
                break;
            }
            if (hiSrc != loSrc || !isTwoStateScalar(graph, hiSrc) || graph.valueSigned(hiSrc)) {
                ok = false;
                break;
            }
            const int srcW = graph.valueWidth(hiSrc);
            if (loLo != 0 || loHi != half - 1 || hiLo != half || hiHi != srcW - 1 ||
                srcW <= half || srcW > 2 * half) {
                ok = false;
                break;
            }
            // For intermediate levels (j < K - 1), source width must be exact power of 2 (2 * half).
            if (j < K - 1 && srcW != 2 * half) {
                ok = false;
                break;
            }
            interior.push_back(hiDef);
            interior.push_back(loDef);
            curFold = hiSrc;
        }
        if (!ok) continue;

        const int srcW = graph.valueWidth(curFold);
        if (srcW < 5 || srcW > 64) continue;
        if (!operandAvailableBefore(graph, plan, boundaries, positions, guards, curFold, idx))
            continue;

        pinned.insert(curFold.index);
        partition::LocalOhToUInt oh;
        oh.source = curFold;
        oh.sourceWidth = srcW;
        oh.resultWidth = K;
        rm.ohToUInt = static_cast<std::int32_t>(plan.ohToUInts.size());
        rm.expressionWidth = K;
        plan.ohToUInts.push_back(oh);
        ++stats.ohToUInts;

        // Safe reverse-topological descending-index DCE of single-use interior fold ops.
        std::sort(interior.begin(), interior.end(), std::greater<std::size_t>{});
        interior.erase(std::unique(interior.begin(), interior.end()), interior.end());
        for (const auto mi : interior) {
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
                    if (uIdx != idx && !plan.members[uIdx].omit) {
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
}

// =============================================================================
// P2.4: LocalWideByteNonZero (`_mm512_test_epi8_mask` for >64-bit `_BitInt`)
// =============================================================================
void planLocalWideByteNonZero(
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
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_WIDE_BYTENZ", true)) return;
    if (node.members.size() < 32 || positions.empty()) return;
    if (!isSingleSegmentUnguarded(graph, node, plan, 2500)) return;

    const Zen4KernelCostModel costModel;

    struct ByteCand {
        std::size_t cmpIdx = 0;
        std::size_t sliceIdx = 0;
        ValueId wideSrc;
        std::uint32_t byteOffset = 0;
        std::size_t regionGuard = partition::noNode;
        std::size_t regionEpoch = 0;
    };

    // Match `ne(sliceStatic(wideSrc, 8*k, 8), 0)` or `reduceOr(sliceStatic(wideSrc, 8*k, 8))`
    // where `wideSrc` is an unsigned two-state scalar with width > 64.
    std::map<std::tuple<std::uint32_t, std::size_t, std::size_t>, std::vector<ByteCand>> groups;
    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto opId = node.members[i];
        const auto& m = plan.members[i];
        if (m.omit || m.replacement.valid() || m.expression >= 0 || m.hasProgSynth() || decoderRows.contains(opId))
            continue;
        const auto k = graph.opKind(opId);
        const auto res = graph.opResults(opId);
        if (res.size() != 1 || !isTwoStateScalar(graph, res[0]) || graph.valueWidth(res[0]) != 1)
            continue;

        ValueId sliceVal{};
        const auto args = graph.opOperands(opId);
        if (k == op::ne && args.size() == 2) {
            if (isZeroLit(graph, args[1])) sliceVal = plan.canonical(args[0]);
            else if (isZeroLit(graph, args[0])) sliceVal = plan.canonical(args[1]);
        } else if (k == op::reduceOr && args.size() == 1) {
            sliceVal = plan.canonical(args[0]);
        }
        if (!sliceVal || !isTwoStateScalar(graph, sliceVal) || graph.valueWidth(sliceVal) != 8)
            continue;

        const auto sDef = graph.valueDef(sliceVal);
        if (!sDef) continue;
        const auto sk = graph.opKind(sDef);
        if (sk != op::sliceStatic && sk != op::sliceDynamic) continue;
        const auto sIt = positions.find(sDef);
        if (sIt == positions.end() || sIt->second >= i || !sameRegionIdx(guards, epochs, sIt->second, i))
            continue;
        int64_t sStartVal = -1, sEndVal = -1;
        if (sk == op::sliceStatic) {
            const auto sStart = readAttribute<int64_t>(graph, sDef, "sliceStart");
            const auto sEnd = readAttribute<int64_t>(graph, sDef, "sliceEnd");
            if (!sStart || !sEnd) continue;
            sStartVal = *sStart;
            sEndVal = *sEnd;
        } else {
            const auto sArgs = graph.opOperands(sDef);
            if (sArgs.size() != 2) continue;
            const auto offBits = simplify::logicConstant(graph, sArgs[1]);
            if (!offBits || offBits->hasUnknown() || offBits->getBitWidth() > 64) continue;
            const auto off = offBits->as<std::uint64_t>();
            if (!off) continue;
            sStartVal = static_cast<int64_t>(*off);
            sEndVal = sStartVal + 7;
        }
        if (sStartVal < 0 || (sStartVal % 8) != 0 || (sEndVal - sStartVal + 1) != 8)
            continue;

        const auto wideSrc = plan.canonical(graph.opOperands(sDef).front());
        if (!isTwoStateScalar(graph, wideSrc) || graph.valueWidth(wideSrc) <= 64) continue;
        const int wideW = graph.valueWidth(wideSrc);
        // Ensure full byte lies strictly inside the defined bit width (no partial top byte!).
        if (sEndVal >= wideW) continue;
        // Wide `_BitInt` must be stored in an addressable variable (boundary/input/local, not a constant).
        if (simplify::logicConstant(graph, wideSrc).has_value()) continue;

        ByteCand bc;
        bc.cmpIdx = i;
        bc.sliceIdx = sIt->second;
        bc.wideSrc = wideSrc;
        bc.byteOffset = static_cast<std::uint32_t>(sStartVal / 8);
        bc.regionGuard = guards.empty() ? partition::noNode : guards[i];
        bc.regionEpoch = epochs.empty() ? 0 : epochs[i];
        groups[{wideSrc.index, bc.regionGuard, bc.regionEpoch}].push_back(bc);
    }

    if (groups.empty()) return;

    // Build exact canonical user lists for reverse-topological DCE of omitted byte slices.
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> canonUsers;
    for (std::size_t j = 0; j < node.members.size(); ++j) {
        const auto& m = plan.members[j];
        if (m.omit) continue;
        visitAllLocalOperands(graph, plan, node.members[j], m, [&](ValueId opnd) {
            auto& u = canonUsers[opnd.index];
            if (u.empty() || u.back() != j) u.push_back(j);
        });
    }

    for (auto& [key, cands] : groups) {
        if (cands.size() < 16) continue;
        // Sort by ascending byteOffset, deduplicating duplicate byte offsets (keep all cmpIdx).
        std::map<std::uint32_t, std::vector<ByteCand>> byByte;
        for (const auto& c : cands) byByte[c.byteOffset].push_back(c);
        if (byByte.size() < 16) continue;

        std::vector<std::uint32_t> offsets;
        offsets.reserve(byByte.size());
        for (const auto& [off, _] : byByte) offsets.push_back(off);

        // Partition into windows spanning at most 64 bytes with >= 16 distinct bytes per window.
        std::size_t pos = 0;
        while (pos < offsets.size()) {
            const std::uint32_t base = offsets[pos];
            std::size_t end = pos;
            while (end < offsets.size() && (offsets[end] - base) < 64U) ++end;
            const std::size_t distinctBytes = end - pos;
            if (distinctBytes < 16) {
                ++pos;
                continue;
            }
            const std::uint32_t spanBytes = (offsets[end - 1] - base) + 1U;
            if (!costModel.evaluateWideByteNonZero(static_cast<std::uint32_t>(distinctBytes)).profitable) {
                pos = end;
                continue;
            }

            // Collect all member indices in this window, sorted by cmpIdx so output 0 is earliest!
            std::vector<ByteCand> winCands;
            for (std::size_t k = pos; k < end; ++k) {
                for (const auto& bc : byByte[offsets[k]]) winCands.push_back(bc);
            }
            std::sort(winCands.begin(), winCands.end(), [](const ByteCand& a, const ByteCand& b) {
                return a.cmpIdx < b.cmpIdx;
            });

            const std::size_t firstCmp = winCands.front().cmpIdx;
            const ValueId wideSrc = winCands.front().wideSrc;
            if (!operandAvailableBefore(graph, plan, boundaries, positions, guards, wideSrc, firstCmp)) {
                pos = end;
                continue;
            }

            const auto wbId = static_cast<std::int32_t>(plan.wideByteNonZeros.size());
            partition::LocalWideByteNonZero wb;
            wb.source = wideSrc;
            wb.byteBase = base;
            wb.byteCount = spanBytes;

            std::unordered_set<std::size_t> winCmpSet;
            winCmpSet.reserve(winCands.size());
            for (std::size_t k = 0; k < winCands.size(); ++k) {
                const auto& bc = winCands[k];
                winCmpSet.insert(bc.cmpIdx);
                auto& cm = plan.members[bc.cmpIdx];
                cm.wideByteNonZero = wbId;
                // Encode `(k == 0)` via separate check in emitter? Wait: emitter knows
                // `lane` in [0, 63], and ONLY emits the mask call the FIRST time `wbId`
                // is encountered in node order! Store `lane = byteOffset - base`, and
                // encode first-emission cleanly by setting `wideByteNonZeroLane = (k == 0 ? lane : lane)` —
                // even cleaner: store negative/positive? No! Store `lane` in [0..63] and set bit 8 (`+256`)
                // on `k == 0`? Even cleaner: emitter tracks `emittedWideByteNz` OR checks `lane & 256`!
                // Using `lane | (k == 0 ? 0x100 : 0)` makes emission 100% stateless & deterministic!
                const std::int32_t lane = static_cast<std::int32_t>(bc.byteOffset - base);
                cm.wideByteNonZeroLane = (k == 0) ? (lane | 0x100) : lane;
                cm.expressionWidth = 1;
            }
            plan.wideByteNonZeros.push_back(std::move(wb));
            ++stats.wideByteNonZeros;
            stats.wideByteNonZeroLanes += winCands.size();

            // Safe DCE of single-use sliceStatic producers whose ONLY users are in winCmpSet.
            std::vector<std::size_t> slices;
            slices.reserve(winCands.size());
            for (const auto& bc : winCands) slices.push_back(bc.sliceIdx);
            std::sort(slices.begin(), slices.end(), std::greater<std::size_t>{});
            slices.erase(std::unique(slices.begin(), slices.end()), slices.end());
            for (const auto si : slices) {
                if (plan.members[si].omit || plan.members[si].hasProgSynth()) continue;
                const auto sOp = node.members[si];
                const auto sRes = graph.opResults(sOp);
                if (sRes.size() != 1) continue;
                const auto sv = sRes[0];
                const auto csv = plan.canonical(sv);
                if (visible.contains(sv) || visible.contains(csv) ||
                    boundaries.contains(sv) || boundaries.contains(csv) ||
                    retainedDecoderValues.contains(sv) || retainedDecoderValues.contains(csv) ||
                    decoderRows.contains(sOp) || graph.valueIsOutput(sv) || graph.valueIsInout(sv))
                    continue;
                bool hasExt = false;
                for (const auto& u : graph.valueUsers(sv)) {
                    if (!positions.contains(u.operation)) { hasExt = true; break; }
                }
                if (hasExt) continue;
                bool allDead = true;
                if (const auto uIt = canonUsers.find(csv.index); uIt != canonUsers.end()) {
                    for (const auto uIdx : uIt->second) {
                        if (!plan.members[uIdx].omit && !winCmpSet.contains(uIdx)) {
                            allDead = false;
                            break;
                        }
                    }
                }
                if (!allDead) continue;
                plan.members[si].omit = true;
                plan.members[si].expression = -1;
            }
            pos = end;
        }
    }
}

// =============================================================================
// P2.2: LocalMatrixSimd (Row-Wise AVX-512 `vpternlogd 0xF8` + `vpshufb`)
//   Transplanted from verified `opt/wave5 @ b1a23528` with exact rev-topo DCE.
// =============================================================================
void planLocalMatrixSimd(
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
    const bool enableMatrix = progsynthEnvEnabled("GRHSIM_PROGSYNTH_MATRIX", true);
    const bool enableSharedPerm = progsynthEnvEnabled("GRHSIM_PROGSYNTH_SHARED_PERM", true);
    if ((!enableMatrix && !enableSharedPerm) || node.members.size() < 24 || positions.empty()) return;
    if (!isSingleSegmentUnguarded(graph, node, plan, 1500)) return;

    const Zen4KernelCostModel costModel;

    // Exact canonicalized live user lists across the entire node (prevents dropping CSE/cache-shared
    // ops or children of live interior bitOrs!).
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> canonUserMembers;
    std::unordered_set<std::uint32_t> pinnedByLocal;
    for (std::size_t j = 0; j < node.members.size(); ++j) {
        const auto& m = plan.members[j];
        if (m.omit) continue;
        const bool special = m.hasProgSynth() || m.expression >= 0 || m.replacement.valid();
        visitAllLocalOperands(graph, plan, node.members[j], m, [&](ValueId opnd) {
            auto& users = canonUserMembers[opnd.index];
            if (users.empty() || users.back() != j) users.push_back(j);
            if (special) pinnedByLocal.insert(opnd.index);
        });
    }

    auto resolveDirectStateFlat = [&](ValueId rawVal, std::size_t rootIdx,
                                      OperationId& stateOut, std::int64_t& flatOut) -> bool {
        stateOut = {};
        flatOut = -1;
        const auto v = plan.canonical(rawVal);
        if (!isTwoStateScalar(graph, v) || graph.valueWidth(v) > 8) return false;
        const auto def = graph.valueDef(v);
        if (!def || graph.opKind(def) != op::registerReadArrayPort) return false;
        const auto it = positions.find(def);
        if (it == positions.end() || it->second >= rootIdx || !sameRegionIdx(guards, epochs, it->second, rootIdx))
            return false;
        const auto stateDecl = partition::stateDeclaration(graph, def);
        const auto stType = dialect::grh::stateLogicalType(graph, stateDecl);
        const auto args = graph.opOperands(def);
        if (stType.kind != ValueType::Logic || stType.domain != LogicDomain::TwoState ||
            stType.leafWidth() > 8 || graph.valueWidth(v) != stType.leafWidth() ||
            stType.shape.empty() || args.size() != stType.shape.size())
            return false;
        std::uint64_t flat = 0;
        for (std::size_t a = 0; a < args.size(); ++a) {
            const auto cBits = simplify::logicConstant(graph, args[a]);
            if (!cBits || cBits->hasUnknown() || cBits->getBitWidth() > 64) return false;
            const auto coord = cBits->as<std::uint64_t>();
            if (!coord || *coord >= static_cast<std::uint64_t>(stType.shape[a])) return false;
            flat = flat * static_cast<std::uint64_t>(stType.shape[a]) + *coord;
        }
        stateOut = stateDecl;
        flatOut = static_cast<std::int64_t>(flat);
        return true;
    };

    struct ReductionTerm {
        ValueId select;
        ValueId data;
        bool invertSelect = false;
    };

    struct RedCand {
        std::size_t rootIdx = 0;
        bool isDot1b = false;
        std::int32_t width = 1;
        std::size_t regionGuard = partition::noNode;
        std::size_t regionEpoch = 0;
        std::vector<ReductionTerm> terms;
        std::vector<ValueId> residuals;
        std::vector<std::size_t> interiorMembers;
    };

    std::vector<RedCand> cands;
    std::vector<std::uint8_t> seenMember(node.members.size(), 0);

    for (std::size_t idx = node.members.size(); idx-- > 0;) {
        if (seenMember[idx]) continue;
        const auto rootOp = node.members[idx];
        const auto& rm = plan.members[idx];
        if (rm.omit || rm.replacement.valid() || rm.expression >= 0 || rm.hasProgSynth() ||
            decoderRows.contains(rootOp))
            continue;
        if (graph.opKind(rootOp) != op::bitOr) continue;
        const auto res = graph.opResults(rootOp);
        if (res.size() != 1) continue;
        const auto rootVal = res[0];
        if (!isTwoStateScalar(graph, rootVal) || graph.valueSigned(rootVal)) continue;
        const auto rootW = graph.valueWidth(rootVal);
        if (rootW < 1 || rootW > 8) continue;

        bool feedsOr = false;
        for (const auto& u : graph.valueUsers(rootVal)) {
            if (graph.opKind(u.operation) != op::bitOr) continue;
            const auto uIt = positions.find(u.operation);
            if (uIt != positions.end() && !plan.members[uIt->second].omit &&
                sameRegionIdx(guards, epochs, uIt->second, idx)) {
                feedsOr = true;
                break;
            }
        }
        if (feedsOr) continue;

        std::vector<ValueId> rawLeaves;
        std::vector<std::size_t> treeMembers;
        std::unordered_set<std::size_t> visited;
        std::vector<ValueId> work{rootVal};
        bool treeOk = true;
        while (!work.empty()) {
            const auto cur = work.back();
            work.pop_back();
            const auto def = graph.valueDef(cur);
            const auto dIt = def ? positions.find(def) : positions.end();
            if (def && dIt != positions.end() && graph.opKind(def) == op::bitOr &&
                sameRegionIdx(guards, epochs, dIt->second, idx) &&
                !decoderRows.contains(def) && !seenMember[dIt->second]) {
                const auto& dm = plan.members[dIt->second];
                if (dm.omit || dm.replacement.valid() || dm.expression >= 0 || dm.hasProgSynth()) {
                    rawLeaves.push_back(cur);
                    continue;
                }
                if (visited.insert(dIt->second).second) {
                    if (dIt->second != idx) treeMembers.push_back(dIt->second);
                    if (visited.size() > 512) { treeOk = false; break; }
                    for (const auto a : graph.opOperands(def)) work.push_back(a);
                }
                continue;
            }
            rawLeaves.push_back(cur);
        }
        if (!treeOk || rawLeaves.size() < 8 || rawLeaves.size() > 64) continue;

        auto extract = [&](bool dot1b) -> std::optional<RedCand> {
            if (dot1b && rootW != 1) return std::nullopt;
            RedCand c;
            c.rootIdx = idx;
            c.isDot1b = dot1b;
            c.width = rootW;
            c.regionGuard = guards.empty() ? partition::noNode : guards[idx];
            c.regionEpoch = epochs.empty() ? 0 : epochs[idx];
            c.interiorMembers = treeMembers;
            for (const auto lv : rawLeaves) {
                if (isZeroLit(graph, lv)) continue;
                const auto lDef = graph.valueDef(lv);
                const auto lIt = lDef ? positions.find(lDef) : positions.end();
                const bool inNode = lDef && lIt != positions.end() && lIt->second < idx &&
                                    sameRegionIdx(guards, epochs, lIt->second, idx) &&
                                    !decoderRows.contains(lDef) &&
                                    !plan.members[lIt->second].omit &&
                                    !plan.members[lIt->second].hasProgSynth();
                ReductionTerm term;
                bool matched = false;
                if (inNode) {
                    if (dot1b) {
                        if (graph.opKind(lDef) == op::bitAnd && graph.opOperands(lDef).size() == 2) {
                            const auto a = graph.opOperands(lDef);
                            if (isTwoStateScalar(graph, a[0]) && isTwoStateScalar(graph, a[1]) &&
                                graph.valueWidth(a[0]) == 1 && graph.valueWidth(a[1]) == 1) {
                                term.select = plan.canonical(a[0]);
                                term.data = plan.canonical(a[1]);
                                term.invertSelect = false;
                                matched = true;
                            }
                        }
                    } else {
                        if (graph.opKind(lDef) == op::mux && graph.opOperands(lDef).size() == 3) {
                            const auto a = graph.opOperands(lDef);
                            if (isTwoStateScalar(graph, a[0]) && graph.valueWidth(a[0]) == 1) {
                                if (isZeroLit(graph, a[2]) && isTwoStateScalar(graph, a[1]) &&
                                    graph.valueWidth(a[1]) == rootW) {
                                    term.select = plan.canonical(a[0]);
                                    term.data = plan.canonical(a[1]);
                                    term.invertSelect = false;
                                    matched = true;
                                } else if (isZeroLit(graph, a[1]) && isTwoStateScalar(graph, a[2]) &&
                                           graph.valueWidth(a[2]) == rootW) {
                                    term.select = plan.canonical(a[0]);
                                    term.data = plan.canonical(a[2]);
                                    term.invertSelect = true;
                                    matched = true;
                                }
                            }
                        } else if (graph.opKind(lDef) == op::bitAnd && graph.opOperands(lDef).size() == 2) {
                            // Also match `bitAnd(replicate(sel, rootW), data)`!
                            const auto a = graph.opOperands(lDef);
                            for (int side = 0; side < 2 && !matched; ++side) {
                                const auto repDef = graph.valueDef(a[side]);
                                if (repDef && graph.opKind(repDef) == op::replicate &&
                                    graph.opOperands(repDef).size() == 1) {
                                    const auto selBit = graph.opOperands(repDef)[0];
                                    const auto datVal = a[1 - side];
                                    if (isTwoStateScalar(graph, selBit) && graph.valueWidth(selBit) == 1 &&
                                        isTwoStateScalar(graph, datVal) && graph.valueWidth(datVal) == rootW) {
                                        term.select = plan.canonical(selBit);
                                        term.data = plan.canonical(datVal);
                                        term.invertSelect = false;
                                        matched = true;
                                    }
                                }
                            }
                        }
                    }
                }
                if (matched) {
                    c.terms.push_back(term);
                    c.interiorMembers.push_back(lIt->second);
                } else {
                    c.residuals.push_back(plan.canonical(lv));
                }
            }
            if (c.terms.size() < 8 || c.terms.size() > 64 || c.residuals.size() > 2) return std::nullopt;
            return c;
        };

        auto cand = extract(false);
        if (!cand) cand = extract(true);
        if (!cand) continue;
        cands.push_back(std::move(*cand));
    }

    if (cands.size() < 4) return;

    std::sort(cands.begin(), cands.end(), [](const RedCand& a, const RedCand& b) {
        return a.rootIdx < b.rootIdx;
    });

    std::vector<std::uint8_t> candUsed(cands.size(), 0);

    auto commitGroup = [&](const std::vector<std::size_t>& grpIdx,
                           bool sharedSelects,
                           const std::vector<std::pair<ValueId, bool>>& canonicalShared,
                           const std::vector<std::vector<std::pair<ValueId, bool>>>& perColOther,
                           OperationId contigState,
                           std::uint64_t contigBase,
                           const std::vector<std::uint8_t>& perm) -> bool {
        const std::size_t M = grpIdx.size();
        const std::size_t N = canonicalShared.size();
        const std::size_t firstRoot = cands[grpIdx.front()].rootIdx;
        for (const auto& [sv, inv] : canonicalShared) {
            (void)inv;
            if (!operandAvailableBefore(graph, plan, boundaries, positions, guards, sv, firstRoot)) return false;
        }
        for (std::size_t j = 0; j < M; ++j) {
            for (std::size_t i = 0; i < N; ++i) {
                if (!operandAvailableBefore(graph, plan, boundaries, positions, guards,
                                            perColOther[j][i].first, firstRoot))
                    return false;
            }
            for (const auto rv : cands[grpIdx[j]].residuals) {
                if (!operandAvailableBefore(graph, plan, boundaries, positions, guards, rv, firstRoot))
                    return false;
            }
        }

        partition::LocalMatrixSimd ms;
        ms.isDot1b = cands[grpIdx.front()].isDot1b;
        ms.sharedSelects = sharedSelects;
        ms.numRows = static_cast<std::uint32_t>(N);
        ms.numCols = static_cast<std::uint32_t>(M);
        ms.resultWidth = 1;
        ms.sharedVals.reserve(N);
        ms.sharedInverts.reserve(N);
        for (const auto& [sv, inv] : canonicalShared) {
            ms.sharedVals.push_back(sv);
            ms.sharedInverts.push_back(inv ? 1u : 0u);
        }
        ms.sharedContigState = contigState;
        ms.sharedContigBase = contigBase;
        ms.sharedPerm = perm;
        ms.matVals.resize(N * M);
        ms.matInverts.resize(N * M, 0u);
        ms.colResiduals.resize(M);
        ms.colWidths.resize(M);
        for (std::size_t j = 0; j < M; ++j) {
            const auto& c = cands[grpIdx[j]];
            ms.resultWidth = std::max(ms.resultWidth, c.width);
            ms.colWidths[j] = c.width;
            ms.colResiduals[j] = c.residuals;
            for (std::size_t i = 0; i < N; ++i) {
                ms.matVals[i * M + j] = perColOther[j][i].first;
                ms.matInverts[i * M + j] = perColOther[j][i].second ? 1u : 0u;
            }
        }

        for (const auto sv : ms.sharedVals) pinnedByLocal.insert(plan.canonical(sv).index);
        for (const auto mv : ms.matVals) pinnedByLocal.insert(plan.canonical(mv).index);
        for (const auto& rvList : ms.colResiduals)
            for (const auto rv : rvList) pinnedByLocal.insert(plan.canonical(rv).index);

        const auto msId = static_cast<std::int32_t>(plan.matrixSimds.size());
        std::unordered_set<std::size_t> grpRootSet;
        grpRootSet.reserve(M);
        for (std::size_t j = 0; j < M; ++j) {
            const auto rIdx = cands[grpIdx[j]].rootIdx;
            grpRootSet.insert(rIdx);
            auto& rm = plan.members[rIdx];
            rm.replacement = {};
            rm.selectTrue = {};
            rm.selectFalse = {};
            rm.select = partition::LocalSelect::None;
            rm.expression = -1;
            rm.expressionWidth = cands[grpIdx[j]].width;
            rm.matrixSimd = msId;
            rm.matrixSimdOutput = static_cast<std::int32_t>(j);
            candUsed[grpIdx[j]] = 1;
        }

        // Strict reverse-topological descending-index DCE (verified in Wave 5.1 b1a23528!).
        std::vector<std::size_t> interiorSorted;
        for (const auto ci : grpIdx)
            for (const auto mi : cands[ci].interiorMembers) interiorSorted.push_back(mi);
        std::sort(interiorSorted.begin(), interiorSorted.end(), std::greater<std::size_t>{});
        interiorSorted.erase(std::unique(interiorSorted.begin(), interiorSorted.end()), interiorSorted.end());

        for (const auto mi : interiorSorted) {
            if (plan.members[mi].omit || plan.members[mi].hasProgSynth()) continue;
            const auto opId = node.members[mi];
            const auto res = graph.opResults(opId);
            if (res.size() != 1) continue;
            const auto rv = res[0];
            const auto crv = plan.canonical(rv);
            if (visible.contains(rv) || visible.contains(crv) ||
                boundaries.contains(rv) || boundaries.contains(crv) ||
                retainedDecoderValues.contains(rv) || retainedDecoderValues.contains(crv) ||
                pinnedByLocal.contains(rv.index) || pinnedByLocal.contains(crv.index) ||
                decoderRows.contains(opId) || graph.valueIsOutput(rv) || graph.valueIsInout(rv))
                continue;
            bool hasExt = false;
            for (const auto& u : graph.valueUsers(rv)) {
                if (!positions.contains(u.operation)) { hasExt = true; break; }
            }
            if (hasExt) continue;
            bool allUsersDead = true;
            if (const auto uIt = canonUserMembers.find(crv.index); uIt != canonUserMembers.end()) {
                for (const auto uIdx : uIt->second) {
                    if (!plan.members[uIdx].omit && !grpRootSet.contains(uIdx)) {
                        allUsersDead = false;
                        break;
                    }
                }
            }
            if (!allUsersDead) continue;
            auto& im = plan.members[mi];
            im.omit = true;
            im.expression = -1;
        }
        plan.matrixSimds.push_back(std::move(ms));
        ++stats.matrixSimds;
        stats.matrixSimdOutputs += M;
        if (contigState) ++stats.sharedPermMatrices;
        return true;
    };

    auto checkContigPerm = [&](const std::vector<std::pair<ValueId, bool>>& vals,
                               std::size_t beforeIdx,
                               OperationId& stateOut,
                               std::uint64_t& baseOut,
                               std::vector<std::uint8_t>& permOut) -> bool {
        stateOut = {};
        baseOut = 0;
        permOut.clear();
        const std::size_t N = vals.size();
        if (N < 8 || N > 64) return false;
        OperationId st{};
        std::vector<std::int64_t> flats(N, -1);
        std::int64_t lo = INT64_MAX, hi = INT64_MIN;
        for (std::size_t i = 0; i < N; ++i) {
            if (vals[i].second) return false;
            OperationId sCur{};
            std::int64_t fCur = -1;
            if (!resolveDirectStateFlat(vals[i].first, beforeIdx, sCur, fCur)) return false;
            if (i == 0) st = sCur;
            else if (sCur != st) return false;
            flats[i] = fCur;
            lo = std::min(lo, fCur);
            hi = std::max(hi, fCur);
        }
        if (!st || hi - lo + 1 != static_cast<std::int64_t>(N)) return false;
        std::vector<std::uint8_t> seen(N, 0);
        permOut.resize(N);
        for (std::size_t i = 0; i < N; ++i) {
            const auto off = static_cast<std::size_t>(flats[i] - lo);
            if (off >= N || seen[off]) return false;
            seen[off] = 1;
            permOut[i] = static_cast<std::uint8_t>(off);
        }
        stateOut = st;
        baseOut = static_cast<std::uint64_t>(lo);
        return true;
    };

    // Step 2A: Shared SELECT set (`tu664` Row-Wise AVX-512 `vpternlogd 0xF8` Matrix SIMD).
    if (enableMatrix) {
        std::map<std::string, std::vector<std::size_t>> bySelKey;
        for (std::size_t ci = 0; ci < cands.size(); ++ci) {
            const auto& c = cands[ci];
            std::vector<std::pair<std::uint32_t, std::uint8_t>> sk;
            sk.reserve(c.terms.size());
            bool dup = false;
            for (const auto& t : c.terms) sk.emplace_back(t.select.index, t.invertSelect ? 1u : 0u);
            std::sort(sk.begin(), sk.end());
            for (std::size_t k = 1; k < sk.size(); ++k)
                if (sk[k] == sk[k - 1]) { dup = true; break; }
            if (dup) continue;
            std::string key = std::to_string(c.isDot1b ? 1 : 0) + "|" + std::to_string(c.regionGuard) + "|" +
                              std::to_string(c.regionEpoch) + "|" + std::to_string(sk.size());
            for (const auto& [vIdx, inv] : sk) {
                key += ",";
                key += std::to_string(vIdx);
                if (inv) key += "!";
            }
            bySelKey[std::move(key)].push_back(ci);
        }

        for (const auto& [key, grp] : bySelKey) {
            if (grp.size() < 4 || grp.size() > 64) continue;
            const auto& rep = cands[grp.front()];
            const std::size_t N = rep.terms.size();
            const std::size_t M = grp.size();

            std::vector<std::pair<ValueId, bool>> sharedSels;
            sharedSels.reserve(N);
            for (const auto& t : rep.terms) sharedSels.emplace_back(t.select, t.invertSelect);
            std::sort(sharedSels.begin(), sharedSels.end(), [](const auto& a, const auto& b) {
                if (a.first.index != b.first.index) return a.first.index < b.first.index;
                return a.second < b.second;
            });

            std::vector<std::vector<std::pair<ValueId, bool>>> perColData(M, std::vector<std::pair<ValueId, bool>>(N));
            for (std::size_t j = 0; j < M; ++j) {
                const auto& c = cands[grp[j]];
                std::unordered_map<std::uint64_t, ValueId> mapSelToDat;
                for (const auto& t : c.terms) {
                    const std::uint64_t k = (static_cast<std::uint64_t>(t.select.index) << 1) |
                                            (t.invertSelect ? 1ULL : 0ULL);
                    mapSelToDat.emplace(k, t.data);
                }
                for (std::size_t i = 0; i < N; ++i) {
                    const std::uint64_t k = (static_cast<std::uint64_t>(sharedSels[i].first.index) << 1) |
                                            (sharedSels[i].second ? 1ULL : 0ULL);
                    perColData[j][i] = {mapSelToDat.at(k), false};
                }
            }

            OperationId contigSt{};
            std::uint64_t contigBase = 0;
            std::vector<std::uint8_t> perm;
            const bool selContig = checkContigPerm(sharedSels, cands[grp.front()].rootIdx, contigSt, contigBase, perm);
            const auto dec = costModel.evaluateMatrixSimd(
                static_cast<std::uint32_t>(N), static_cast<std::uint32_t>(M),
                rep.isDot1b, selContig, false);
            if (!dec.profitable) continue;

            commitGroup(grp, /*sharedSelects=*/true, sharedSels, perColData, contigSt, contigBase, perm);
        }
    }

    // Step 2B: Shared DATA set forming a verified contiguous permutation (`tu907` class).
    if (enableSharedPerm) {
        std::map<std::string, std::vector<std::size_t>> byDatKey;
        for (std::size_t ci = 0; ci < cands.size(); ++ci) {
            if (candUsed[ci]) continue;
            const auto& c = cands[ci];
            std::vector<std::uint32_t> dk;
            dk.reserve(c.terms.size());
            bool dup = false;
            for (const auto& t : c.terms) dk.push_back(t.data.index);
            std::sort(dk.begin(), dk.end());
            for (std::size_t k = 1; k < dk.size(); ++k)
                if (dk[k] == dk[k - 1]) { dup = true; break; }
            if (dup) continue;
            std::string key = std::to_string(c.isDot1b ? 1 : 0) + "|" + std::to_string(c.regionGuard) + "|" +
                              std::to_string(c.regionEpoch) + "|" + std::to_string(dk.size());
            for (const auto vIdx : dk) {
                key += ",";
                key += std::to_string(vIdx);
            }
            byDatKey[std::move(key)].push_back(ci);
        }

        for (const auto& [key, grp] : byDatKey) {
            if (grp.size() < 4 || grp.size() > 64) continue;
            const auto& rep = cands[grp.front()];
            const std::size_t N = rep.terms.size();
            const std::size_t M = grp.size();

            std::vector<std::pair<ValueId, bool>> sharedData;
            sharedData.reserve(N);
            for (const auto& t : rep.terms) sharedData.emplace_back(t.data, false);
            std::sort(sharedData.begin(), sharedData.end(), [](const auto& a, const auto& b) {
                return a.first.index < b.first.index;
            });

            OperationId contigSt{};
            std::uint64_t contigBase = 0;
            std::vector<std::uint8_t> perm;
            if (!checkContigPerm(sharedData, cands[grp.front()].rootIdx, contigSt, contigBase, perm))
                continue;

            const auto dec = costModel.evaluateSharedPerm(
                static_cast<std::uint32_t>(N), static_cast<std::uint32_t>(M),
                rep.isDot1b, false);
            if (!dec.profitable) continue;

            std::vector<std::vector<std::pair<ValueId, bool>>> perColSel(M, std::vector<std::pair<ValueId, bool>>(N));
            for (std::size_t j = 0; j < M; ++j) {
                const auto& c = cands[grp[j]];
                std::unordered_map<std::uint32_t, std::pair<ValueId, bool>> mapDatToSel;
                for (const auto& t : c.terms) mapDatToSel.emplace(t.data.index, std::make_pair(t.select, t.invertSelect));
                for (std::size_t i = 0; i < N; ++i) perColSel[j][i] = mapDatToSel.at(sharedData[i].first.index);
            }

            commitGroup(grp, /*sharedSelects=*/false, sharedData, perColSel, contigSt, contigBase, perm);
        }
    }
}

} // namespace wolvrix::lib::transform::progsynth
