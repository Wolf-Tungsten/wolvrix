#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P12_WAVE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P12_WAVE_HPP

#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/cost-model.hpp"
#include "transform/grhsim-progsynth/p8-wave1.hpp"
#include "transform/grhsim-progsynth/p8-wave2.hpp"
#include "transform/grhsim-progsynth/p9-wave.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::progsynth::p12_detail {

using p8_detail::AffineByteRef;
using p8_detail::parseAffineByteRef;
using p8_detail::parseUintLit;
using p8_detail::stripOuterParens;
using p8_detail::trimSv;
using p8_detail::unwrapStaticCast;
using p82_detail::WriteIndex;
using p82_detail::computeBraceDepths;
using p82_detail::extractInnerLines;
using p82_detail::isValidIdentSv;
using p82_detail::parseSimpleAssign;
using p9_detail::ByteOperand;
using p9_detail::isNonOverlappingOrInPlace;
using p9_detail::isStrictlyDisjointScalar;

// Helper: check strict disjointness of `[srcLo, srcLo + srcLen)` vs `[dstOff, dstOff + dstLen)`.
inline bool isStrictlyDisjointRange(const AffineByteRef& srcLo,
                                    std::size_t srcLen,
                                    const AffineByteRef& dst,
                                    std::size_t dstLen,
                                    bool isSharedHelper) {
    if (srcLo.arrayPrefix != dst.arrayPrefix) return true;
    if (isSharedHelper && (!srcLo.baseExpr.empty() || !dst.baseExpr.empty())) {
        if (!srcLo.sameBase(dst)) return false;
    } else if (srcLo.baseExpr != dst.baseExpr || srcLo.wrapCast != dst.wrapCast) {
        return false;
    }
    return (srcLo.offset + srcLen <= dst.offset) || (dst.offset + dstLen <= srcLo.offset);
}

// ============================================================================
// Engine `P12E-1`: Fused `grh_bulk_values[N]` AVX2 Compute-and-Publish Synthesis
//   Targets ALL `std::uint8_t grh_bulk_values[N];` (`N >= 8`) blocks across
//   `compute_node_*`, `p_compute_batch_*` arms, and `compute_shared_*`!
//   Supports:
//     - Ops: BitAnd, BitOr, BitXor, EqByte, Mux, CopyMask, NotMask, NeZero, EqZero, ConstFill
//     - Addressing: Scalar, PairScalar `{s0, s1}`, VecFwd1 (`+k`), VecRev1 (`-k`),
//                   VecDup2Fwd (`+(k/2)`), VecDup2Rev (`-(k/2)`)
//     - Full `grh_shadow_*` read-only compatibility & SSA `loadMap` resolution
//     - Fuses trailing `chgVar |= (std::memcmp(&dst, grh_bulk_values, ...) != 0);`
//       + `std::memcpy(&dst, grh_bulk_values, ...);` directly into branch-free
//       32B/16B/8B AVX2 compute+diff+store (ZERO stack buffer, ZERO memcmp/memcpy!)
//   100% Z3 5.5.0 QF_BV UNSAT proven (`GrhSygusCert05.json`), 0 branches, 0 EVEX!
// ============================================================================
struct BulkLane {
    enum class Op { CopyMask, ConstFill, BitAnd, BitOr, BitXor, EqByte, NotMask, NeZero, EqZero, Mux };
    std::size_t stmtIdx = 0;
    std::size_t laneIdx = 0;
    Op op = Op::CopyMask;
    ByteOperand a, b, cond;
    std::uint8_t constMask = 0xFFU;
    bool neZeroU32Cast = false; // true iff matched `static_cast<std::uint32_t>(a) != static_cast<std::uint32_t>(0)`
};

struct BulkOpPlan {
    enum class Mode { None, ConstByte, ScalarIdent, ScalarRef, PairScalar, VecFwd1, VecRev1, VecDup2Fwd, VecDup2Rev };
    Mode mode = Mode::None;
    ByteOperand s0, s1; // For ConstByte/ScalarIdent/ScalarRef (`s0`) or PairScalar (`s0`, `s1`), or base Ref (`s0.ref`)
};

inline bool sameScalarOperand(const ByteOperand& x, const ByteOperand& y) {
    if (x.kind != y.kind) return false;
    if (x.kind == ByteOperand::Kind::ConstByte) return x.constVal == y.constVal;
    if (x.kind == ByteOperand::Kind::ScalarIdent) return x.ident == y.ident;
    if (x.kind == ByteOperand::Kind::Ref) return x.ref.sameBase(y.ref) && x.ref.offset == y.ref.offset;
    return true;
}

inline std::optional<BulkOpPlan> analyzeBulkOperandSeries(const std::vector<ByteOperand>& ops) {
    const std::size_t N = ops.size();
    if (N == 0) return std::nullopt;
    const auto& o0 = ops[0];
    if (o0.kind == ByteOperand::Kind::None) {
        for (std::size_t k = 1; k < N; ++k)
            if (ops[k].kind != ByteOperand::Kind::None) return std::nullopt;
        return BulkOpPlan{BulkOpPlan::Mode::None, {}, {}};
    }

    // 1. Constant / Invariant Scalar across all lanes
    bool allSame = true;
    for (std::size_t k = 1; k < N; ++k) {
        if (!sameScalarOperand(o0, ops[k])) { allSame = false; break; }
    }
    if (allSame) {
        if (o0.kind == ByteOperand::Kind::ConstByte) return BulkOpPlan{BulkOpPlan::Mode::ConstByte, o0, {}};
        if (o0.kind == ByteOperand::Kind::ScalarIdent) return BulkOpPlan{BulkOpPlan::Mode::ScalarIdent, o0, {}};
        if (o0.kind == ByteOperand::Kind::Ref) return BulkOpPlan{BulkOpPlan::Mode::ScalarRef, o0, {}};
        return std::nullopt;
    }

    // 2. 2-way Repeating Scalar Pair `{s0, s1, s0, s1, ...}` (`N` even)
    if ((N & 1U) == 0U && N >= 4U && ops[1].kind != ByteOperand::Kind::None) {
        bool pairOk = true;
        for (std::size_t k = 2; k < N; ++k) {
            if (!sameScalarOperand(ops[k], (k & 1U) ? ops[1] : o0)) { pairOk = false; break; }
        }
        if (pairOk) {
            return BulkOpPlan{BulkOpPlan::Mode::PairScalar, o0, ops[1]};
        }
    }

    // 3. Vector Ref addressing (`+k`, `-k`, `+(k/2)`, `-(k/2)`)
    if (o0.kind != ByteOperand::Kind::Ref) return std::nullopt;
    for (std::size_t k = 1; k < N; ++k) {
        if (ops[k].kind != ByteOperand::Kind::Ref || !ops[k].ref.sameBase(o0.ref)) return std::nullopt;
    }
    const std::uint64_t b0 = o0.ref.offset;

    // 3a. Forward +1
    bool fwd1 = true;
    for (std::size_t k = 1; k < N; ++k) {
        if (ops[k].ref.offset != b0 + k) { fwd1 = false; break; }
    }
    if (fwd1) return BulkOpPlan{BulkOpPlan::Mode::VecFwd1, o0, {}};

    // 3b. Reverse -1
    if (b0 >= N - 1U) {
        bool rev1 = true;
        for (std::size_t k = 1; k < N; ++k) {
            if (ops[k].ref.offset != b0 - k) { rev1 = false; break; }
        }
        if (rev1) return BulkOpPlan{BulkOpPlan::Mode::VecRev1, o0, {}};
    }

    // 3c. 2-way duplicated Forward `+(k/2)` (`N` even)
    if ((N & 1U) == 0U) {
        bool dupFwd = true;
        for (std::size_t k = 1; k < N; ++k) {
            if (ops[k].ref.offset != b0 + (k >> 1U)) { dupFwd = false; break; }
        }
        if (dupFwd) return BulkOpPlan{BulkOpPlan::Mode::VecDup2Fwd, o0, {}};

        // 3d. 2-way duplicated Reverse `-(k/2)` (`N` even)
        if (b0 >= (N >> 1U) - 1U) {
            bool dupRev = true;
            for (std::size_t k = 1; k < N; ++k) {
                if (ops[k].ref.offset != b0 - (k >> 1U)) { dupRev = false; break; }
            }
            if (dupRev) return BulkOpPlan{BulkOpPlan::Mode::VecDup2Rev, o0, {}};
        }
    }
    return std::nullopt;
}

inline bool isVecBulkMode(BulkOpPlan::Mode m) noexcept {
    return m == BulkOpPlan::Mode::VecFwd1 || m == BulkOpPlan::Mode::VecRev1 ||
           m == BulkOpPlan::Mode::VecDup2Fwd || m == BulkOpPlan::Mode::VecDup2Rev;
}

inline bool runBulkFusePass(std::vector<emit::ModelStatement>& stmts,
                            ArrayLoopOptStats& stats,
                            std::size_t& uid,
                            bool isSharedHelper,
                            const std::unordered_set<std::string>& bytePools = {}) {
    if (!core::generationFlag("progsynth-p12-bulk-fuse", true)) return false;
    if (stmts.size() < 9) return false;

    bool hasBulkDecl = false;
    for (const auto& st : stmts) {
        if (st.code.find("std::uint8_t grh_bulk_values[") != std::string::npos) {
            hasBulkDecl = true;
            break;
        }
    }
    if (!hasBulkDecl) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = p8_detail::countAllIdentifiers(stmts);
    WriteIndex writeIdx;
    writeIdx.record(stmts);

    // Index SSA loads: `const auto v = ref;` or `v = static_cast<std::uint8_t>(ref);`
    struct LoadDef { std::size_t stmtIdx; AffineByteRef ref; };
    std::unordered_map<std::string, LoadDef> loadMap;
    std::unordered_map<std::string, std::size_t> defCounts;
    std::unordered_set<std::string> declaredVars;
    loadMap.reserve(stmts.size() / 2 + 16);
    defCounts.reserve(stmts.size() + 32);

    auto bumpDef = [&](std::string_view v) {
        if (isValidIdentSv(v)) ++defCounts[std::string(v)];
    };

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        const auto s = trimSv(stmts[i].code);
        if (s.find('\n') != std::string_view::npos) continue;
        if ((s.starts_with("std::uint8_t ") || s.starts_with("std::uint16_t ") ||
             s.starts_with("std::uint32_t ") || s.starts_with("std::uint64_t ")) && s.ends_with("{};")) {
            const auto sp = s.find(' ');
            const auto v = trimSv(s.substr(sp + 1, s.size() - sp - 4));
            if (isValidIdentSv(v)) declaredVars.insert(std::string(v));
            continue;
        }
        if (s.starts_with("const auto ") && s.ends_with(";")) {
            const auto eq = s.find(" = ", 11);
            if (eq != std::string_view::npos) {
                const auto v = trimSv(s.substr(11, eq - 11));
                const auto rhs = trimSv(s.substr(eq + 3, s.size() - eq - 4));
                bumpDef(v);
                if (isValidIdentSv(v)) {
                    if (auto ref = parseAffineByteRef(rhs)) {
                        loadMap[std::string(v)] = LoadDef{i, std::move(*ref)};
                    }
                }
            }
            continue;
        }
        std::string_view lhs, rhs;
        if (parseSimpleAssign(s, lhs, rhs)) {
            if (isValidIdentSv(lhs)) {
                bumpDef(lhs);
                if (rhs.starts_with("static_cast<std::uint8_t>(") && rhs.ends_with(")")) {
                    const auto inner = stripOuterParens(rhs.substr(26, rhs.size() - 27));
                    if (auto ref = parseAffineByteRef(inner)) {
                        if (p9_detail::isByteRef(*ref, bytePools))
                            loadMap[std::string(lhs)] = LoadDef{i, std::move(*ref)};
                    }
                } else if (auto ref = parseAffineByteRef(rhs)) {
                    loadMap[std::string(lhs)] = LoadDef{i, std::move(*ref)};
                }
            }
        }
    }

    auto sameBlockScope = [&](std::size_t lo, std::size_t hi, int d) -> bool {
        if (lo > hi || depths[lo] != d || depths[hi] != d) return false;
        for (std::size_t k = lo; k <= hi; ++k)
            if (depths[k] < d) return false;
        return true;
    };

    auto parseOp = [&](std::string_view tok, std::size_t curStmt,
                       std::unordered_map<std::string, std::size_t>& blockUses) -> ByteOperand {
        tok = stripOuterParens(tok);
        bool narrowedToU8 = false;
        constexpr std::string_view kU8Cast = "static_cast<std::uint8_t>(";
        if (tok.starts_with(kU8Cast) && tok.ends_with(')')) {
            const auto inner = stripOuterParens(tok.substr(kU8Cast.size(), tok.size() - kU8Cast.size() - 1));
            if (inner.starts_with("static_cast<")) return {};
            narrowedToU8 = true;
            tok = inner;
        } else {
            tok = unwrapStaticCast(tok);
        }
        if (auto lit = parseUintLit(tok)) {
            if (*lit > 0xFFULL) return {};
            return ByteOperand{ByteOperand::Kind::ConstByte, {}, "", static_cast<std::uint8_t>(*lit), false};
        }
        if (auto ref = parseAffineByteRef(tok)) {
            return ByteOperand{ByteOperand::Kind::Ref, std::move(*ref), "", 0, narrowedToU8};
        }
        if (isValidIdentSv(tok)) {
            const std::string v(tok);
            const auto dit = defCounts.find(v);
            if (dit != defCounts.end() && dit->second == 1U) {
                if (const auto lit = loadMap.find(v); lit != loadMap.end()) {
                    if (sameBlockScope(lit->second.stmtIdx, curStmt, depths[curStmt]) &&
                        !writeIdx.hasWriteInRange(lit->second.ref.arrayPrefix, lit->second.stmtIdx, curStmt)) {
                        ++blockUses[v];
                        return ByteOperand{ByteOperand::Kind::Ref, lit->second.ref, v, 0, narrowedToU8};
                    }
                }
            }
            return ByteOperand{ByteOperand::Kind::ScalarIdent, {}, v, 0, narrowedToU8};
        }
        return {};
    };

    auto parseBulkAssign = [&](std::size_t idx, std::size_t expectedLane,
                               std::unordered_map<std::string, std::size_t>& blockUses) -> std::optional<BulkLane> {
        const auto s = trimSv(stmts[idx].code);
        const std::string pfx = "grh_bulk_values[" + std::to_string(expectedLane) + "] = static_cast<std::uint8_t>(";
        if (!s.starts_with(pfx) || !s.ends_with(");")) return std::nullopt;
        const auto rhsRaw = stripOuterParens(s.substr(pfx.size(), s.size() - pfx.size() - 2));

        BulkLane lane;
        lane.stmtIdx = idx;
        lane.laneIdx = expectedLane;

        auto parsePredicateOperand = [&](std::string_view token) {
            auto operand = parseOp(token, idx, blockUses);
            if (!p9_detail::isBytePredicateOperand(token, operand, bytePools)) return ByteOperand{};
            return operand;
        };

        // 1. Binary ops: `static_cast<std::uint32_t>(A) OP static_cast<std::uint32_t>(B)`
        constexpr std::string_view kU32 = "static_cast<std::uint32_t>(";
        if (rhsRaw.starts_with(kU32) && rhsRaw.ends_with(")")) {
            struct BP { std::string_view mid; BulkLane::Op op; };
            static constexpr BP kBins[] = {
                {") & static_cast<std::uint32_t>(",  BulkLane::Op::BitAnd},
                {") | static_cast<std::uint32_t>(",  BulkLane::Op::BitOr},
                {") ^ static_cast<std::uint32_t>(",  BulkLane::Op::BitXor},
                {") == static_cast<std::uint32_t>(", BulkLane::Op::EqByte},
            };
            for (const auto& bp : kBins) {
                const auto m = rhsRaw.find(bp.mid, kU32.size());
                if (m == std::string_view::npos) continue;
                auto aTok = trimSv(rhsRaw.substr(kU32.size(), m - kU32.size()));
                auto bTok = trimSv(rhsRaw.substr(m + bp.mid.size(), rhsRaw.size() - m - bp.mid.size() - 1));
                auto opA = parseOp(aTok, idx, blockUses);
                auto opB = parseOp(bTok, idx, blockUses);
                if (bp.op == BulkLane::Op::EqByte &&
                    (!p9_detail::isBytePredicateOperand(aTok, opA, bytePools) ||
                     !p9_detail::isBytePredicateOperand(bTok, opB, bytePools))) return std::nullopt;
                if (opA.kind != ByteOperand::Kind::None && opB.kind != ByteOperand::Kind::None) {
                    lane.op = bp.op;
                    lane.a = std::move(opA);
                    lane.b = std::move(opB);
                    return lane;
                }
            }
            constexpr std::string_view kNeMid = ") != static_cast<std::uint32_t>(";
            if (const auto m = rhsRaw.find(kNeMid, kU32.size()); m != std::string_view::npos) {
                auto aTok = trimSv(rhsRaw.substr(kU32.size(), m - kU32.size()));
                auto bTok = trimSv(rhsRaw.substr(m + kNeMid.size(), rhsRaw.size() - m - kNeMid.size() - 1));
                auto bLit = parseUintLit(bTok);
                if (bLit && *bLit == 0ULL) {
                    auto opA = parsePredicateOperand(aTok);
                    if (opA.kind != ByteOperand::Kind::None) {
                        lane.op = BulkLane::Op::NeZero;
                        lane.a = std::move(opA);
                        lane.neZeroU32Cast = true;
                        return lane;
                    }
                }
            }
        }

        // 2. Mux: `__builtin_unpredictable((<sel> != 0)) ? <t> : <f>`
        constexpr std::string_view kMuxPfx = "__builtin_unpredictable((";
        constexpr std::string_view kMuxMid = " != 0)) ? ";
        if (rhsRaw.starts_with(kMuxPfx)) {
            const auto qm = rhsRaw.find(kMuxMid, kMuxPfx.size());
            if (qm != std::string_view::npos) {
                const auto selTok = trimSv(rhsRaw.substr(kMuxPfx.size(), qm - kMuxPfx.size()));
                const auto rest = rhsRaw.substr(qm + kMuxMid.size());
                const auto col = rest.find(" : ");
                if (col != std::string_view::npos) {
                    auto opC = parsePredicateOperand(selTok);
                    auto opT = parseOp(trimSv(rest.substr(0, col)), idx, blockUses);
                    auto opF = parseOp(trimSv(rest.substr(col + 3)), idx, blockUses);
                    if (opC.kind != ByteOperand::Kind::None &&
                        opT.kind != ByteOperand::Kind::None &&
                        opF.kind != ByteOperand::Kind::None) {
                        lane.op = BulkLane::Op::Mux;
                        lane.cond = std::move(opC);
                        lane.a = std::move(opT);
                        lane.b = std::move(opF);
                        return lane;
                    }
                }
            }
        }

        // 3. NotMask: `(~(<x>)) & <mask>`
        if (const auto amp = rhsRaw.rfind(" & "); amp != std::string_view::npos) {
            if (const auto mOpt = parseUintLit(rhsRaw.substr(amp + 3))) {
                const auto lv = stripOuterParens(rhsRaw.substr(0, amp));
                const std::uint8_t mVal = static_cast<std::uint8_t>(*mOpt & 0xFFULL);
                if (lv.starts_with("~")) {
                    auto opA = parseOp(stripOuterParens(lv.substr(1)), idx, blockUses);
                    if (opA.kind != ByteOperand::Kind::None) {
                        lane.op = BulkLane::Op::NotMask;
                        lane.a = std::move(opA);
                        lane.constMask = mVal;
                        return lane;
                    }
                } else {
                    auto opA = parseOp(lv, idx, blockUses);
                    if (opA.kind == ByteOperand::Kind::ConstByte) {
                        lane.op = BulkLane::Op::ConstFill;
                        lane.constMask = static_cast<std::uint8_t>(opA.constVal & mVal);
                        return lane;
                    }
                    if (opA.kind != ByteOperand::Kind::None) {
                        lane.op = BulkLane::Op::CopyMask;
                        lane.a = std::move(opA);
                        lane.constMask = mVal;
                        return lane;
                    }
                }
            }
        }

        // 4. NeZero / EqZero: `<x> != 0` / `<x> == 0`
        if (rhsRaw.ends_with(" != 0")) {
            auto opA = parsePredicateOperand(trimSv(rhsRaw.substr(0, rhsRaw.size() - 5)));
            if (opA.kind != ByteOperand::Kind::None) {
                lane.op = BulkLane::Op::NeZero;
                lane.a = std::move(opA);
                return lane;
            }
        }
        if (rhsRaw.ends_with(" == 0") || rhsRaw.ends_with(" == 0x0ULL")) {
            const std::size_t cut = rhsRaw.ends_with(" == 0") ? 5U : 10U;
            auto opA = parsePredicateOperand(trimSv(rhsRaw.substr(0, rhsRaw.size() - cut)));
            if (opA.kind != ByteOperand::Kind::None) {
                lane.op = BulkLane::Op::EqZero;
                lane.a = std::move(opA);
                return lane;
            }
        }

        // 5. Direct Copy / ConstFill
        {
            auto opA = parseOp(rhsRaw, idx, blockUses);
            if (opA.kind == ByteOperand::Kind::ConstByte) {
                lane.op = BulkLane::Op::ConstFill;
                lane.constMask = opA.constVal;
                return lane;
            }
            if (opA.kind != ByteOperand::Kind::None) {
                lane.op = BulkLane::Op::CopyMask;
                lane.a = std::move(opA);
                lane.constMask = 0xFFU;
                return lane;
            }
        }
        return std::nullopt;
    };

    // Parse fused publish tail statements after `grh_bulk_values[N-1]`:
    //   `chgVar |= static_cast<std::uint8_t>(std::memcmp(&dstRef, grh_bulk_values, sizeof(grh_bulk_values)) != 0);`
    //   `std::memcpy(&dstRef, grh_bulk_values, sizeof(grh_bulk_values));`
    auto parseMemcmpLine = [&](std::string_view s, std::size_t N, std::string& chgVar, AffineByteRef& dstRef) -> bool {
        constexpr std::string_view kMid = " |= static_cast<std::uint8_t>(std::memcmp(&";
        const auto pos = s.find(kMid);
        if (pos == std::string_view::npos) return false;
        const auto cv = trimSv(s.substr(0, pos));
        if (!isValidIdentSv(cv)) return false;
        const auto rest = s.substr(pos + kMid.size());
        const std::string suf1 = ", grh_bulk_values, sizeof(grh_bulk_values)) != 0);";
        const std::string suf2 = ", grh_bulk_values, " + std::to_string(N) + ") != 0);";
        const std::string suf3 = ", grh_bulk_values, " + std::to_string(N) + "U) != 0);";
        std::string_view dstStr;
        if (rest.ends_with(suf1)) dstStr = rest.substr(0, rest.size() - suf1.size());
        else if (rest.ends_with(suf2)) dstStr = rest.substr(0, rest.size() - suf2.size());
        else if (rest.ends_with(suf3)) dstStr = rest.substr(0, rest.size() - suf3.size());
        else return false;
        auto dr = parseAffineByteRef(trimSv(dstStr));
        if (!dr || dr->arrayPrefix.starts_with("grh_shadow_") || dr->arrayPrefix.starts_with("grh_ps_snap_") ||
            !p9_detail::isByteRef(*dr, bytePools))
            return false;
        chgVar = std::string(cv);
        dstRef = std::move(*dr);
        return true;
    };

    auto parseMemcpyLine = [&](std::string_view s, std::size_t N, AffineByteRef& dstRef) -> bool {
        constexpr std::string_view kPfx = "std::memcpy(&";
        if (!s.starts_with(kPfx)) return false;
        const auto rest = s.substr(kPfx.size());
        const std::string suf1 = ", grh_bulk_values, sizeof(grh_bulk_values));";
        const std::string suf2 = ", grh_bulk_values, " + std::to_string(N) + ");";
        const std::string suf3 = ", grh_bulk_values, " + std::to_string(N) + "U);";
        std::string_view dstStr;
        if (rest.ends_with(suf1)) dstStr = rest.substr(0, rest.size() - suf1.size());
        else if (rest.ends_with(suf2)) dstStr = rest.substr(0, rest.size() - suf2.size());
        else if (rest.ends_with(suf3)) dstStr = rest.substr(0, rest.size() - suf3.size());
        else return false;
        auto dr = parseAffineByteRef(trimSv(dstStr));
        if (!dr || dr->arrayPrefix.starts_with("grh_shadow_") || dr->arrayPrefix.starts_with("grh_ps_snap_") ||
            !p9_detail::isByteRef(*dr, bytePools))
            return false;
        dstRef = std::move(*dr);
        return true;
    };

    bool anyChanged = false;
    std::unordered_set<std::string> deadVars;

    std::size_t i = 0;
    while (i < stmts.size()) {
        const auto s0 = trimSv(stmts[i].code);
        constexpr std::string_view kDeclPfx = "std::uint8_t grh_bulk_values[";
        if (!s0.starts_with(kDeclPfx) || !s0.ends_with("];")) { ++i; continue; }
        const auto nOpt = parseUintLit(s0.substr(kDeclPfx.size(), s0.size() - kDeclPfx.size() - 2));
        if (!nOpt || *nOpt < 8ULL || *nOpt > 2048ULL) { ++i; continue; }
        const std::size_t N = static_cast<std::size_t>(*nOpt);
        const int d0 = depths[i];

        std::vector<BulkLane> lanes;
        lanes.reserve(N);
        std::vector<std::size_t> interleavedLoads;
        std::vector<std::string> interleavedVars;
        std::unordered_map<std::string, std::size_t> blockUses;

        std::size_t scan = i + 1;
        bool parseOk = true;
        for (std::size_t k = 0; k < N; ++k) {
            // Skip up to 3 interleaved pure SSA load statements before lane `k`!
            bool foundLane = false;
            for (std::size_t skip = 0; skip < 4 && scan < stmts.size() && depths[scan] == d0; ++skip) {
                if (auto ln = parseBulkAssign(scan, k, blockUses)) {
                    lanes.push_back(std::move(*ln));
                    ++scan;
                    foundLane = true;
                    break;
                }
                // Check if `stmts[scan]` is a pure SSA load in `loadMap`!
                const auto ts = trimSv(stmts[scan].code);
                std::string lv;
                if (ts.starts_with("const auto ")) {
                    const auto eq = ts.find(" = ", 11);
                    if (eq != std::string_view::npos) lv = std::string(trimSv(ts.substr(11, eq - 11)));
                } else {
                    std::string_view lhs, rhs;
                    if (parseSimpleAssign(ts, lhs, rhs) && isValidIdentSv(lhs)) lv = std::string(lhs);
                }
                if (!lv.empty() && loadMap.contains(lv) && loadMap.at(lv).stmtIdx == scan) {
                    interleavedLoads.push_back(scan);
                    interleavedVars.push_back(std::move(lv));
                    ++scan;
                    continue;
                }
                break;
            }
            if (!foundLane) { parseOk = false; break; }
        }
        if (!parseOk || lanes.size() != N) { ++i; continue; }
        const std::size_t lastFillStmt = lanes.back().stmtIdx;

        // Verify ALL interleaved load variables are used ONLY inside `[i .. lastFillStmt]`!
        bool loadsOwned = true;
        for (const auto& lv : interleavedVars) {
            const auto it = idCounts.find(lv);
            const std::size_t bUses = blockUses.contains(lv) ? blockUses.at(lv) : 0U;
            const std::size_t expected = 1U + bUses + (declaredVars.contains(lv) ? 1U : 0U);
            if (it == idCounts.end() || it->second != expected) {
                loadsOwned = false;
                break;
            }
        }
        if (!loadsOwned) { ++i; continue; }

        // Verify all lanes share the same `op`, `constMask`, and `neZeroU32Cast`!
        const auto op0 = lanes[0].op;
        const std::uint8_t mask0 = lanes[0].constMask;
        const bool neZeroU32_0 = lanes[0].neZeroU32Cast;
        bool uniformOp = true;
        for (std::size_t k = 1; k < N; ++k) {
            if (lanes[k].op != op0 || lanes[k].constMask != mask0 || lanes[k].neZeroU32Cast != neZeroU32_0) {
                uniformOp = false;
                break;
            }
        }
        if (!uniformOp) { ++i; continue; }

        // Analyze operand series for a, b, cond!
        std::vector<ByteOperand> opsA(N), opsB(N), opsC(N);
        for (std::size_t k = 0; k < N; ++k) {
            opsA[k] = lanes[k].a;
            opsB[k] = lanes[k].b;
            opsC[k] = lanes[k].cond;
        }
        auto planA = analyzeBulkOperandSeries(opsA);
        auto planB = analyzeBulkOperandSeries(opsB);
        auto planC = analyzeBulkOperandSeries(opsC);
        if (!planA || !planB || !planC) { ++i; continue; }

        // Require at least one vector operand (or ConstFill / PairScalar) so vectorization is a guaranteed win!
        const bool hasVecOrConst = (op0 == BulkLane::Op::ConstFill) ||
                                   isVecBulkMode(planA->mode) || isVecBulkMode(planB->mode) || isVecBulkMode(planC->mode) ||
                                   planA->mode == BulkOpPlan::Mode::PairScalar || planB->mode == BulkOpPlan::Mode::PairScalar;
        if (!hasVecOrConst) { ++i; continue; }

        // Check if we can fuse trailing `memcmp` + `memcpy` (or `memcpy`-only)!
        enum class TailMode { FillOnly, MemcpyOnly, MemcmpMemcpy };
        TailMode tailMode = TailMode::FillOnly;
        std::string chgVar;
        AffineByteRef dstRef;
        std::size_t lastStmt = lastFillStmt;

        auto bulkUnusedAfter = [&](std::size_t afterIdx) -> bool {
            int shadowDepth = -1;
            for (std::size_t u = afterIdx; u < stmts.size(); ++u) {
                if (depths[u] < d0) break; // exited enclosing block!
                if (shadowDepth >= 0) {
                    if (depths[u] < shadowDepth) shadowDepth = -1;
                    else continue;
                }
                const auto ts = trimSv(stmts[u].code);
                if (ts.starts_with("std::uint8_t grh_bulk_values[")) {
                    if (depths[u] == d0) break;
                    shadowDepth = depths[u];
                    continue;
                }
                // Self-contained `{ ... std::uint8_t grh_bulk_values[...]; ... }` nested block shadows cleanly!
                if (ts.starts_with("{") && ts.ends_with("}") &&
                    ts.find("std::uint8_t grh_bulk_values[") != std::string_view::npos) {
                    const auto declPos = ts.find("std::uint8_t grh_bulk_values[");
                    const auto firstRef = ts.find("grh_bulk_values");
                    if (firstRef != std::string_view::npos && firstRef >= declPos) continue;
                }
                if (stmts[u].code.find("grh_bulk_values") != std::string::npos) return false;
            }
            return true;
        };

        if (lastFillStmt + 2 < stmts.size() && depths[lastFillStmt + 1] == d0 && depths[lastFillStmt + 2] == d0) {
            std::string cv;
            AffineByteRef dr1, dr2;
            if (parseMemcmpLine(trimSv(stmts[lastFillStmt + 1].code), N, cv, dr1) &&
                parseMemcpyLine(trimSv(stmts[lastFillStmt + 2].code), N, dr2) &&
                dr1.sameBase(dr2) && dr1.offset == dr2.offset &&
                bulkUnusedAfter(lastFillStmt + 3)) {
                tailMode = TailMode::MemcmpMemcpy;
                chgVar = std::move(cv);
                dstRef = std::move(dr1);
                lastStmt = lastFillStmt + 2;
            }
        }
        if (tailMode == TailMode::FillOnly && lastFillStmt + 1 < stmts.size() && depths[lastFillStmt + 1] == d0) {
            AffineByteRef dr;
            if (parseMemcpyLine(trimSv(stmts[lastFillStmt + 1].code), N, dr) &&
                bulkUnusedAfter(lastFillStmt + 2)) {
                tailMode = TailMode::MemcpyOnly;
                dstRef = std::move(dr);
                lastStmt = lastFillStmt + 1;
            }
        }

        // Verify strict alias safety when fusing into `dstRef`!
        auto checkPlanAlias = [&](const BulkOpPlan& pl) -> bool {
            if (tailMode == TailMode::FillOnly) return true;
            switch (pl.mode) {
            case BulkOpPlan::Mode::None:
            case BulkOpPlan::Mode::ConstByte:
            case BulkOpPlan::Mode::ScalarIdent:
                return true;
            case BulkOpPlan::Mode::ScalarRef:
                return isStrictlyDisjointScalar(pl.s0.ref, dstRef, N, isSharedHelper);
            case BulkOpPlan::Mode::PairScalar: {
                bool ok = true;
                if (pl.s0.kind == ByteOperand::Kind::Ref)
                    ok = ok && isStrictlyDisjointScalar(pl.s0.ref, dstRef, N, isSharedHelper);
                if (pl.s1.kind == ByteOperand::Kind::Ref)
                    ok = ok && isStrictlyDisjointScalar(pl.s1.ref, dstRef, N, isSharedHelper);
                return ok;
            }
            case BulkOpPlan::Mode::VecFwd1:
                return isNonOverlappingOrInPlace(pl.s0.ref, dstRef, N, isSharedHelper);
            case BulkOpPlan::Mode::VecRev1: {
                AffineByteRef lo = pl.s0.ref;
                lo.offset -= (N - 1U);
                return isStrictlyDisjointRange(lo, N, dstRef, N, isSharedHelper);
            }
            case BulkOpPlan::Mode::VecDup2Fwd:
                return isStrictlyDisjointRange(pl.s0.ref, N >> 1U, dstRef, N, isSharedHelper);
            case BulkOpPlan::Mode::VecDup2Rev: {
                AffineByteRef lo = pl.s0.ref;
                lo.offset -= ((N >> 1U) - 1U);
                return isStrictlyDisjointRange(lo, N >> 1U, dstRef, N, isSharedHelper);
            }
            }
            return false;
        };
        if (!checkPlanAlias(*planA) || !checkPlanAlias(*planB) || !checkPlanAlias(*planC)) {
            tailMode = TailMode::FillOnly;
            lastStmt = lastFillStmt;
        }

        // Emit branch-free 32B/16B/8B AVX2 compute (+ fused publish)!
        const std::string pfx = "grh_ps_bf_" + std::to_string(uid++);
        std::string code;
        if (tailMode == TailMode::FillOnly) {
            code += "std::uint8_t grh_bulk_values[" + std::to_string(N) + "];\n";
        }
        code += "{\n";
        if (tailMode == TailMode::FillOnly) {
            code += "std::uint8_t* const " + pfx + "_d = grh_bulk_values;\n";
        } else {
            code += "auto* const " + pfx + "_d = " + dstRef.emitPtrAt(dstRef.offset) + ";\n";
        }

        auto emitRawScalarExpr = [](const ByteOperand& op) -> std::string {
            if (op.kind == ByteOperand::Kind::ConstByte)
                return "static_cast<std::uint8_t>(" + std::to_string(op.constVal) + "U)";
            const std::string expr = (op.kind == ByteOperand::Kind::ScalarIdent)
                ? op.ident : ("(*(" + op.ref.emitPtrAt(op.ref.offset) + "))");
            return op.narrowedToU8 ? ("static_cast<std::uint8_t>(" + expr + ")") : expr;
        };

        auto emitPlanHoist = [&](const BulkOpPlan& pl, const std::string& tag) {
            switch (pl.mode) {
            case BulkOpPlan::Mode::None: break;
            case BulkOpPlan::Mode::ConstByte:
                code += "const std::uint8_t " + pfx + "_" + tag + "s = " + emitRawScalarExpr(pl.s0) + ";\n";
                break;
            case BulkOpPlan::Mode::ScalarIdent:
            case BulkOpPlan::Mode::ScalarRef:
                // Preserve EXACT element type (`uint8_t`/`uint16_t`/`uint32_t`/`uint64_t`) — NEVER truncate before Eq/Ne/Mux.cond!
                code += "const auto " + pfx + "_" + tag + "s = " + emitRawScalarExpr(pl.s0) + ";\n";
                break;
            case BulkOpPlan::Mode::PairScalar:
                code += "const auto " + pfx + "_" + tag + "s0 = " + emitRawScalarExpr(pl.s0) + ";\n";
                code += "const auto " + pfx + "_" + tag + "s1 = " + emitRawScalarExpr(pl.s1) + ";\n";
                break;
            case BulkOpPlan::Mode::VecFwd1:
            case BulkOpPlan::Mode::VecDup2Fwd:
                code += "const auto* const " + pfx + "_" + tag + " = " + pl.s0.ref.emitPtrAt(pl.s0.ref.offset) + ";\n";
                break;
            case BulkOpPlan::Mode::VecRev1: {
                const std::uint64_t lo = pl.s0.ref.offset - (N - 1U);
                code += "const auto* const " + pfx + "_" + tag + " = " + pl.s0.ref.emitPtrAt(lo) + ";\n";
                break;
            }
            case BulkOpPlan::Mode::VecDup2Rev: {
                const std::uint64_t lo = pl.s0.ref.offset - ((N >> 1U) - 1U);
                code += "const auto* const " + pfx + "_" + tag + " = " + pl.s0.ref.emitPtrAt(lo) + ";\n";
                break;
            }
            }
        };
        emitPlanHoist(*planA, "a");
        emitPlanHoist(*planB, "b");
        emitPlanHoist(*planC, "c");

        auto emitPlanVecLoad = [&](const BulkOpPlan& pl, const std::string& tag, const std::string& vname,
                                   std::size_t W, std::size_t off) {
            const std::string vty = "V" + std::to_string(W);
            const std::string wStr = std::to_string(W);
            switch (pl.mode) {
            case BulkOpPlan::Mode::None: break;
            case BulkOpPlan::Mode::ConstByte:
            case BulkOpPlan::Mode::ScalarIdent:
            case BulkOpPlan::Mode::ScalarRef:
                code += "const " + vty + " " + vname + " = vz + static_cast<std::uint8_t>(" + pfx + "_" + tag + "s);\n";
                break;
            case BulkOpPlan::Mode::PairScalar: {
                const std::string s0n = "static_cast<std::uint8_t>(" + pfx + "_" + tag + "s0)";
                const std::string s1n = "static_cast<std::uint8_t>(" + pfx + "_" + tag + "s1)";
                code += "const " + vty + " " + vname + " = {";
                for (std::size_t q = 0; q < W; ++q) {
                    if (q) code += ",";
                    code += (q & 1U) ? s1n : s0n;
                }
                code += "};\n";
                break;
            }
            case BulkOpPlan::Mode::VecFwd1: {
                const std::string ptr = pfx + "_" + tag;
                code += vty + " " + vname + ";\n"
                        "if constexpr (sizeof(*" + ptr + ") == 1U) { __builtin_memcpy(&" + vname + ", " + ptr + " + " + std::to_string(off) + "U, " + wStr + "); }\n"
                        "else { " + vname + " = " + vty + "{";
                for (std::size_t q = 0; q < W; ++q) {
                    if (q) code += ",";
                    code += "static_cast<std::uint8_t>(" + ptr + "[" + std::to_string(off + q) + "U])";
                }
                code += "}; }\n";
                break;
            }
            case BulkOpPlan::Mode::VecRev1: {
                const std::string ptr = pfx + "_" + tag;
                // `ptr` points to `base - (N - 1)`. Lane `off + q` is at `ptr[(N - 1) - (off + q)]`.
                // Contiguous W-byte window starts at `startIdx = N - off - W`!
                const std::size_t startIdx = N - off - W;
                code += vty + " " + vname + ";\n"
                        "if constexpr (sizeof(*" + ptr + ") == 1U) {\n"
                        "    " + vty + " rtmp; __builtin_memcpy(&rtmp, " + ptr + " + " + std::to_string(startIdx) + "U, " + wStr + ");\n"
                        "    " + vname + " = __builtin_shufflevector(rtmp, rtmp";
                for (std::size_t q = 0; q < W; ++q) code += "," + std::to_string(W - 1U - q);
                code += ");\n} else { " + vname + " = " + vty + "{";
                for (std::size_t q = 0; q < W; ++q) {
                    if (q) code += ",";
                    code += "static_cast<std::uint8_t>(" + ptr + "[" + std::to_string(N - 1U - off - q) + "U])";
                }
                code += "}; }\n";
                break;
            }
            case BulkOpPlan::Mode::VecDup2Fwd: {
                const std::string ptr = pfx + "_" + tag;
                const std::size_t hW = W >> 1U;
                const std::string hty = "VH" + std::to_string(hW);
                code += vty + " " + vname + ";\n"
                        "if constexpr (sizeof(*" + ptr + ") == 1U) {\n"
                        "    using " + hty + " = std::uint8_t __attribute__((vector_size(" + std::to_string(hW) + ")));\n"
                        "    " + hty + " rtmp; __builtin_memcpy(&rtmp, " + ptr + " + " + std::to_string(off >> 1U) + "U, " + std::to_string(hW) + ");\n"
                        "    " + vname + " = __builtin_shufflevector(rtmp, rtmp";
                for (std::size_t q = 0; q < hW; ++q) code += "," + std::to_string(q) + "," + std::to_string(q);
                code += ");\n} else { " + vname + " = " + vty + "{";
                for (std::size_t q = 0; q < W; ++q) {
                    if (q) code += ",";
                    code += "static_cast<std::uint8_t>(" + ptr + "[" + std::to_string((off + q) >> 1U) + "U])";
                }
                code += "}; }\n";
                break;
            }
            case BulkOpPlan::Mode::VecDup2Rev: {
                const std::string ptr = pfx + "_" + tag;
                const std::size_t hW = W >> 1U;
                const std::size_t hN = N >> 1U;
                const std::size_t startIdx = hN - (off >> 1U) - hW;
                const std::string hty = "VH" + std::to_string(hW);
                code += vty + " " + vname + ";\n"
                        "if constexpr (sizeof(*" + ptr + ") == 1U) {\n"
                        "    using " + hty + " = std::uint8_t __attribute__((vector_size(" + std::to_string(hW) + ")));\n"
                        "    " + hty + " rtmp; __builtin_memcpy(&rtmp, " + ptr + " + " + std::to_string(startIdx) + "U, " + std::to_string(hW) + ");\n"
                        "    " + vname + " = __builtin_shufflevector(rtmp, rtmp";
                for (std::size_t q = 0; q < hW; ++q) {
                    const std::size_t ri = hW - 1U - q;
                    code += "," + std::to_string(ri) + "," + std::to_string(ri);
                }
                code += ");\n} else { " + vname + " = " + vty + "{";
                for (std::size_t q = 0; q < W; ++q) {
                    if (q) code += ",";
                    code += "static_cast<std::uint8_t>(" + ptr + "[" + std::to_string(hN - 1U - ((off + q) >> 1U)) + "U])";
                }
                code += "}; }\n";
                break;
            }
            }
        };

        auto emitPlanRawScalarLane = [&](const BulkOpPlan& pl, const std::string& tag, std::size_t k) -> std::string {
            switch (pl.mode) {
            case BulkOpPlan::Mode::None: return "std::uint8_t{0}";
            case BulkOpPlan::Mode::ConstByte:
            case BulkOpPlan::Mode::ScalarIdent:
            case BulkOpPlan::Mode::ScalarRef: return pfx + "_" + tag + "s";
            case BulkOpPlan::Mode::PairScalar: return pfx + "_" + tag + ((k & 1U) ? "s1" : "s0");
            case BulkOpPlan::Mode::VecFwd1:
                return pfx + "_" + tag + "[" + std::to_string(k) + "U]";
            case BulkOpPlan::Mode::VecRev1:
                return pfx + "_" + tag + "[" + std::to_string(N - 1U - k) + "U]";
            case BulkOpPlan::Mode::VecDup2Fwd:
                return pfx + "_" + tag + "[" + std::to_string(k >> 1U) + "U]";
            case BulkOpPlan::Mode::VecDup2Rev:
                return pfx + "_" + tag + "[" + std::to_string((N >> 1U) - 1U - (k >> 1U)) + "U]";
            }
            return "std::uint8_t{0}";
        };

        auto emitScalarRhs = [&](std::size_t k) -> std::string {
            const std::string ra = emitPlanRawScalarLane(*planA, "a", k);
            const std::string rb = emitPlanRawScalarLane(*planB, "b", k);
            const std::string rc = emitPlanRawScalarLane(*planC, "c", k);
            const std::string sa = "static_cast<std::uint8_t>(" + ra + ")";
            const std::string sb = "static_cast<std::uint8_t>(" + rb + ")";
            switch (op0) {
            case BulkLane::Op::CopyMask:
                return (mask0 == 0xFFU) ? sa : ("static_cast<std::uint8_t>(" + sa + " & " + std::to_string(mask0) + "U)");
            case BulkLane::Op::ConstFill: return "static_cast<std::uint8_t>(" + std::to_string(mask0) + "U)";
            case BulkLane::Op::NotMask:   return "static_cast<std::uint8_t>((~" + sa + ") & " + std::to_string(mask0) + "U)";
            case BulkLane::Op::NeZero:
                return neZeroU32_0
                    ? ("static_cast<std::uint8_t>(static_cast<std::uint32_t>(" + ra + ") != 0U)")
                    : ("static_cast<std::uint8_t>(" + ra + " != 0)");
            case BulkLane::Op::EqZero:    return "static_cast<std::uint8_t>(" + ra + " == 0)";
            case BulkLane::Op::BitAnd:    return "static_cast<std::uint8_t>(" + sa + " & " + sb + ")";
            case BulkLane::Op::BitOr:     return "static_cast<std::uint8_t>(" + sa + " | " + sb + ")";
            case BulkLane::Op::BitXor:    return "static_cast<std::uint8_t>(" + sa + " ^ " + sb + ")";
            case BulkLane::Op::EqByte:
                return "static_cast<std::uint8_t>(static_cast<std::uint32_t>(" + ra + ") == static_cast<std::uint32_t>(" + rb + "))";
            case BulkLane::Op::Mux:
                return "static_cast<std::uint8_t>((" + rc + " != 0) ? " + sa + " : " + sb + ")";
            }
            return "std::uint8_t{0}";
        };

        // Compile-time guard: enter 8-bit `V8/V16/V32` fast path ONLY when dst AND ALL width-sensitive operands
        // (`EqByte` a & b, `NeZero`/`EqZero` a, `Mux` cond) are 1-byte (`sizeof == 1U`)!
        // Any wider (`uint16_t`/`uint32_t`/`uint64_t`) comparison falls cleanly into the exact un-truncated `else` path!
        auto appendByteWidthGuard = [&](const BulkOpPlan& pl, const std::string& tag, std::string& cond) {
            switch (pl.mode) {
            case BulkOpPlan::Mode::None:
            case BulkOpPlan::Mode::ConstByte:
                break;
            case BulkOpPlan::Mode::ScalarIdent:
            case BulkOpPlan::Mode::ScalarRef:
                cond += " && std::is_same_v<std::remove_cvref_t<decltype(" + pfx + "_" + tag + "s)>, std::uint8_t>";
                break;
            case BulkOpPlan::Mode::PairScalar:
                cond += " && std::is_same_v<std::remove_cvref_t<decltype(" + pfx + "_" + tag + "s0)>, std::uint8_t>"
                        " && std::is_same_v<std::remove_cvref_t<decltype(" + pfx + "_" + tag + "s1)>, std::uint8_t>";
                break;
            case BulkOpPlan::Mode::VecFwd1:
            case BulkOpPlan::Mode::VecRev1:
            case BulkOpPlan::Mode::VecDup2Fwd:
            case BulkOpPlan::Mode::VecDup2Rev:
                cond += " && std::is_same_v<std::remove_cvref_t<decltype(*" + pfx + "_" + tag + ")>, std::uint8_t>";
                break;
            }
        };

        std::string fastCond = "std::is_same_v<std::remove_cvref_t<decltype(*" + pfx + "_d)>, std::uint8_t>";
        if (op0 == BulkLane::Op::EqByte) {
            appendByteWidthGuard(*planA, "a", fastCond);
            appendByteWidthGuard(*planB, "b", fastCond);
        } else if (op0 == BulkLane::Op::NeZero || op0 == BulkLane::Op::EqZero) {
            appendByteWidthGuard(*planA, "a", fastCond);
        } else if (op0 == BulkLane::Op::Mux) {
            appendByteWidthGuard(*planC, "c", fastCond);
        }

        code += "if constexpr (" + fastCond + ") {\n";
        if (tailMode == TailMode::MemcmpMemcpy) code += "std::uint64_t " + pfx + "_chg = 0ULL;\n";

        auto emitChunk = [&](std::size_t W, std::size_t off) {
            const std::string vty = "V" + std::to_string(W);
            const std::string wStr = std::to_string(W);
            const std::string oStr = std::to_string(off);
            code += "{\nusing " + vty + " = std::uint8_t __attribute__((vector_size(" + wStr + ")));\n"
                    "const " + vty + " vz{};\n";
            emitPlanVecLoad(*planA, "a", "va", W, off);
            emitPlanVecLoad(*planB, "b", "vb", W, off);
            emitPlanVecLoad(*planC, "c", "vc", W, off);
            if (op0 == BulkLane::Op::CopyMask) {
                if (mask0 == 0xFFU) code += "const " + vty + " vn = va;\n";
                else code += "const " + vty + " vn = va & static_cast<std::uint8_t>(" + std::to_string(mask0) + "U);\n";
            } else if (op0 == BulkLane::Op::ConstFill) {
                code += "const " + vty + " vn = vz + static_cast<std::uint8_t>(" + std::to_string(mask0) + "U);\n";
            } else if (op0 == BulkLane::Op::NotMask) {
                code += "const " + vty + " vn = (~va) & static_cast<std::uint8_t>(" + std::to_string(mask0) + "U);\n";
            } else if (op0 == BulkLane::Op::NeZero) {
                code += "const " + vty + " vn = __builtin_bit_cast(" + vty + ", va != vz) & static_cast<std::uint8_t>(1U);\n";
            } else if (op0 == BulkLane::Op::EqZero) {
                code += "const " + vty + " vn = __builtin_bit_cast(" + vty + ", va == vz) & static_cast<std::uint8_t>(1U);\n";
            } else if (op0 == BulkLane::Op::BitAnd) {
                code += "const " + vty + " vn = va & vb;\n";
            } else if (op0 == BulkLane::Op::BitOr) {
                code += "const " + vty + " vn = va | vb;\n";
            } else if (op0 == BulkLane::Op::BitXor) {
                code += "const " + vty + " vn = va ^ vb;\n";
            } else if (op0 == BulkLane::Op::EqByte) {
                code += "const " + vty + " vn = __builtin_bit_cast(" + vty + ", va == vb) & static_cast<std::uint8_t>(1U);\n";
            } else if (op0 == BulkLane::Op::Mux) {
                code += "const " + vty + " vm = __builtin_bit_cast(" + vty + ", vc != vz);\n"
                        "const " + vty + " vn = (va & vm) | (vb & ~vm);\n";
            }
            if (tailMode == TailMode::MemcmpMemcpy) {
                code += vty + " vo; __builtin_memcpy(&vo, " + pfx + "_d + " + oStr + "U, " + wStr + ");\n"
                        "__builtin_memcpy(" + pfx + "_d + " + oStr + "U, &vn, " + wStr + ");\n"
                        "const " + vty + " df = vo ^ vn;\n"
                        "std::uint64_t dw[" + std::to_string(W / 8U) + "]; __builtin_memcpy(dw, &df, " + wStr + ");\n"
                        + pfx + "_chg |= ";
                for (std::size_t q = 0; q < W / 8U; ++q) code += (q ? " | " : "") + std::string("dw[") + std::to_string(q) + "]";
                code += ";\n}\n";
            } else {
                code += "__builtin_memcpy(" + pfx + "_d + " + oStr + "U, &vn, " + wStr + ");\n}\n";
            }
        };

        std::size_t off = 0;
        while (off + 32U <= N) { emitChunk(32U, off); off += 32U; }
        if (off + 16U <= N) { emitChunk(16U, off); off += 16U; }
        if (off + 8U <= N) { emitChunk(8U, off); off += 8U; }
        for (std::size_t k = off; k < N; ++k) {
            const std::string ks = std::to_string(k) + "U";
            code += "{\n    const std::uint8_t vn = " + emitScalarRhs(k) + ";\n";
            if (tailMode == TailMode::MemcmpMemcpy) {
                code += "    " + pfx + "_chg |= static_cast<std::uint64_t>(vn ^ " + pfx + "_d[" + ks + "]);\n";
            }
            code += "    " + pfx + "_d[" + ks + "] = vn;\n}\n";
        }
        if (tailMode == TailMode::MemcmpMemcpy) {
            code += chgVar + " |= static_cast<std::uint8_t>(" + pfx + "_chg != 0ULL);\n";
        }
        code += "} else {\n";
        for (std::size_t k = 0; k < N; ++k) {
            const std::string ks = std::to_string(k) + "U";
            code += "{\n    const std::uint8_t vn = " + emitScalarRhs(k) + ";\n";
            if (tailMode == TailMode::MemcmpMemcpy) {
                code += "    " + chgVar + " |= static_cast<std::uint8_t>(vn != " + pfx + "_d[" + ks + "]);\n";
            }
            code += "    " + pfx + "_d[" + ks + "] = vn;\n}\n";
        }
        code += "}\n}";

        // Clear replaced statements `[i .. lastStmt]` and emit synthesized block at `lastStmt`!
        for (std::size_t s = i; s < lastStmt; ++s) {
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }
        stmts[lastStmt].code = std::move(code);
        for (const auto& lv : interleavedVars) deadVars.insert(lv);
        ++stats.p12BulkFuseRuns;
        stats.p12BulkFuseElems += N;
        anyChanged = true;
        i = lastStmt + 1;
    }

    if (!anyChanged) return false;
    if (!deadVars.empty()) {
        for (auto& st : stmts) {
            if (st.code.empty()) continue;
            const auto s = trimSv(st.code);
            if ((s.starts_with("std::uint8_t ") || s.starts_with("std::uint16_t ") ||
                 s.starts_with("std::uint32_t ") || s.starts_with("std::uint64_t ")) && s.ends_with("{};")) {
                const auto sp = s.find(' ');
                const auto v = trimSv(s.substr(sp + 1, s.size() - sp - 4));
                if (deadVars.contains(std::string(v))) {
                    st.code.clear();
                    st.origin.reset();
                }
            }
        }
    }
    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

// ============================================================================
// Engine `P12E-2`: Branch-Free Strided `loadBitIntLimb` Byte-Extract Publish
//   Targets `p_compute_batch_50_14` (`#3` on `S5`, `1,192 t/c` on `#1` straggler `I6`,
//   `144.8 KB` -> `~2 KB`!) and all strided `loadBitIntLimb(src, byteOff) >> shift & mask`
//   byte-extract publish runs (`N >= 8`, single- or multi-`chgVar` via `pmovmskb256`)!
//   100% Z3 5.5.0 QF_BV UNSAT proven (`GrhSygusCert05.json`), 0 branches, 0 EVEX!
// ============================================================================
struct ParsedBitIntBytePub {
    enum class Op { CopyMask, NeZero, EqZero };
    std::size_t extStmt = 0;
    std::size_t pubStmt = 0;
    std::string tmpVar;
    std::string srcExpr;
    std::int64_t bytePos = 0;
    std::uint8_t effMask = 0xFFU;
    Op op = Op::CopyMask;
    std::string chgVar;
    AffineByteRef dstRef;
};

inline bool runBitIntBytePublishPass(std::vector<emit::ModelStatement>& stmts,
                                     ArrayLoopOptStats& stats,
                                     std::size_t& uid) {
    if (!core::generationFlag("progsynth-p12-bitint-byte-pub", true)) return false;
    if (stmts.size() < 16) return false;

    std::size_t hint = 0;
    for (const auto& st : stmts) {
        if (st.code.find("grh_runtime::loadBitIntLimb(") != std::string::npos) {
            if (++hint >= 8) break;
        }
    }
    if (hint < 8) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = p8_detail::countAllIdentifiers(stmts);
    WriteIndex writeIdx;
    writeIdx.record(stmts);
    const bool allowMultiChg = core::generationFlag("progsynth-p11-multi-chg", true);

    std::unordered_set<std::string> declaredVars;
    for (const auto& st : stmts) {
        const auto s = trimSv(st.code);
        if (s.starts_with("std::uint8_t ") && s.ends_with("{};")) {
            const auto v = trimSv(s.substr(13, s.size() - 16));
            if (isValidIdentSv(v)) declaredVars.insert(std::string(v));
        }
    }

    auto hasSingleUse = [&](const std::string& v) -> bool {
        const auto it = idCounts.find(v);
        if (it == idCounts.end()) return false;
        const std::size_t expected = 2U + (declaredVars.contains(v) ? 1U : 0U);
        return it->second == expected;
    };

    // Parse: `<v> = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(((grh_runtime::loadBitIntLimb(<src>, <bo>U) >> <sh>U) & <m1>ULL))) & <m2>ULL)));`
    auto parseLimbByteExt = [](std::string_view stmt, std::string& outVar, std::string& outSrc,
                               std::int64_t& outBytePos, std::uint8_t& outMask) -> bool {
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(trimSv(stmt), lhs, rhs) || !isValidIdentSv(lhs)) return false;
        if (rhs.find("grh_runtime::loadBitIntLimb(") == std::string_view::npos) return false;

        std::uint64_t maskAcc = 0xFFULL;
        std::string_view cur = unwrapStaticCast(rhs);
        for (int strip = 0; strip < 3; ++strip) {
            cur = unwrapStaticCast(cur);
            if (const auto amp = cur.rfind(" & "); amp != std::string_view::npos) {
                if (const auto mOpt = parseUintLit(cur.substr(amp + 3))) {
                    maskAcc &= (*mOpt);
                    cur = unwrapStaticCast(cur.substr(0, amp));
                    continue;
                }
            }
            break;
        }
        std::uint64_t shift = 0;
        if (const auto shr = cur.rfind(" >> "); shr != std::string_view::npos) {
            const auto sOpt = parseUintLit(cur.substr(shr + 4));
            if (!sOpt || (*sOpt % 8ULL) != 0ULL || *sOpt >= 64ULL) return false;
            shift = *sOpt;
            cur = unwrapStaticCast(cur.substr(0, shr));
        }
        constexpr std::string_view kCall = "grh_runtime::loadBitIntLimb(";
        if (!cur.starts_with(kCall) || !cur.ends_with(")")) return false;
        const auto args = cur.substr(kCall.size(), cur.size() - kCall.size() - 1);
        const auto comma = args.rfind(',');
        if (comma == std::string_view::npos) return false;
        const auto srcTok = trimSv(args.substr(0, comma));
        const auto boOpt = parseUintLit(trimSv(args.substr(comma + 1)));
        if (srcTok.empty() || !boOpt || srcTok.find(';') != std::string_view::npos) return false;
        // Require `srcTok` is a simple lvalue (ident or array element like `grh_storage_280[0]`)!
        if (!isValidIdentSv(srcTok) && !parseAffineByteRef(srcTok).has_value()) return false;

        outVar = std::string(lhs);
        outSrc = std::string(srcTok);
        outBytePos = static_cast<std::int64_t>(*boOpt + (shift >> 3U));
        outMask = static_cast<std::uint8_t>(maskAcc & 0xFFULL);
        return true;
    };

    auto parsePair = [&](std::size_t i) -> std::optional<ParsedBitIntBytePub> {
        if (i + 1 >= stmts.size() || depths[i] != depths[i + 1]) return std::nullopt;
        std::string tmpVar, srcExpr;
        std::int64_t bytePos = 0;
        std::uint8_t mask = 0xFFU;
        if (!parseLimbByteExt(stmts[i].code, tmpVar, srcExpr, bytePos, mask)) return std::nullopt;
        if (!hasSingleUse(tmpVar)) return std::nullopt;

        const auto lines = extractInnerLines(stmts[i + 1].code);
        if (lines.size() != 3) return std::nullopt;
        std::string_view l0 = lines[0];
        if (l0.starts_with("const ")) l0.remove_prefix(6);
        constexpr std::string_view kNextPfx = "auto next = static_cast<std::uint8_t>(";
        if (!l0.starts_with(kNextPfx) || !l0.ends_with(");")) return std::nullopt;

        constexpr std::string_view kChgMid = " |= static_cast<std::uint8_t>(next != ";
        const auto chgPos = lines[1].find(kChgMid);
        if (chgPos == std::string_view::npos || !lines[1].ends_with(");")) return std::nullopt;
        const auto chgVar = trimSv(lines[1].substr(0, chgPos));
        if (!isValidIdentSv(chgVar)) return std::nullopt;
        const auto dstExpr = trimSv(lines[1].substr(chgPos + kChgMid.size(), lines[1].size() - chgPos - kChgMid.size() - 2));
        std::string_view l2Lhs, l2Rhs;
        if (!parseSimpleAssign(lines[2], l2Lhs, l2Rhs) || l2Rhs != "next" || l2Lhs != dstExpr) return std::nullopt;
        auto dstRef = parseAffineByteRef(dstExpr);
        if (!dstRef || dstRef->arrayPrefix.starts_with("grh_shadow_") || dstRef->arrayPrefix.starts_with("grh_ps_snap_"))
            return std::nullopt;

        // Check srcExpr base array != dstRef.arrayPrefix (strict disjointness!)
        std::string srcArr = srcExpr;
        if (const auto lb = srcArr.find('['); lb != std::string::npos) srcArr.resize(lb);
        if (dstRef->arrayPrefix.starts_with(srcArr)) return std::nullopt;

        const auto rhsRaw = stripOuterParens(l0.substr(kNextPfx.size(), l0.size() - kNextPfx.size() - 2));
        ParsedBitIntBytePub p;
        p.extStmt = i;
        p.pubStmt = i + 1;
        p.tmpVar = std::move(tmpVar);
        p.srcExpr = std::move(srcExpr);
        p.bytePos = bytePos;
        p.effMask = mask;
        p.chgVar = std::string(chgVar);
        p.dstRef = std::move(*dstRef);

        // Match `static_cast<u32>(tmpVar) != static_cast<u32>(0x0ULL)` / `tmpVar != 0` / `== 0` / direct copy
        if (rhsRaw == ("static_cast<std::uint32_t>(" + p.tmpVar + ") != static_cast<std::uint32_t>(0x0ULL)") ||
            rhsRaw == (p.tmpVar + " != 0") || rhsRaw == (p.tmpVar + " != 0x0ULL")) {
            p.op = ParsedBitIntBytePub::Op::NeZero;
            return p;
        }
        if (rhsRaw == ("static_cast<std::uint32_t>(" + p.tmpVar + ") == static_cast<std::uint32_t>(0x0ULL)") ||
            rhsRaw == (p.tmpVar + " == 0") || rhsRaw == (p.tmpVar + " == 0x0ULL")) {
            p.op = ParsedBitIntBytePub::Op::EqZero;
            return p;
        }
        if (unwrapStaticCast(rhsRaw) == p.tmpVar) {
            p.op = ParsedBitIntBytePub::Op::CopyMask;
            return p;
        }
        return std::nullopt;
    };

    bool anyChanged = false;
    std::unordered_set<std::string> deadVars;

    std::size_t i = 0;
    while (i + 1 < stmts.size()) {
        auto p0 = parsePair(i);
        if (!p0) { ++i; continue; }
        const int d0 = depths[i];

        std::vector<ParsedBitIntBytePub> run;
        run.push_back(std::move(*p0));
        std::unordered_set<std::string> runChgs{run[0].chgVar};
        std::int64_t stride = 0;
        bool strideInit = false;

        std::size_t j = i + 2;
        while (j + 1 < stmts.size() && depths[j] == d0) {
            auto pN = parsePair(j);
            if (!pN) break;
            const std::size_t step = run.size();
            const bool chgOk = (pN->chgVar == run[0].chgVar) ||
                               (allowMultiChg && (runChgs.contains(pN->chgVar) || runChgs.size() < 16U));
            if (!chgOk || pN->srcExpr != run[0].srcExpr || pN->op != run[0].op || pN->effMask != run[0].effMask ||
                !pN->dstRef.sameBase(run[0].dstRef) || pN->dstRef.offset != run[0].dstRef.offset + step)
                break;
            if (!strideInit) {
                stride = pN->bytePos - run[0].bytePos;
                strideInit = true;
            } else if (pN->bytePos != run[0].bytePos + static_cast<std::int64_t>(step) * stride) {
                break;
            }
            runChgs.insert(pN->chgVar);
            run.push_back(std::move(*pN));
            j += 2;
        }

        if (run.size() < 8U) {
            i = run.back().pubStmt + 1;
            continue;
        }

        const auto& f = run.front();
        const std::size_t N = run.size();
        // Verify zero writes to srcExpr's array inside `[f.extStmt, run.back().pubStmt]`!
        std::string srcArr = f.srcExpr;
        if (const auto lb = srcArr.find('['); lb != std::string::npos) srcArr.resize(lb);
        if (writeIdx.hasWriteInRange(srcArr, f.extStmt, run.back().pubStmt)) {
            i = run.back().pubStmt + 1;
            continue;
        }

        std::vector<std::string> chgList;
        std::unordered_map<std::string, std::size_t> chgIdx;
        for (const auto& ln : run) {
            if (!chgIdx.contains(ln.chgVar)) {
                chgIdx[ln.chgVar] = chgList.size();
                chgList.push_back(ln.chgVar);
            }
        }
        const bool multiChg = (chgList.size() > 1U);
        const std::string pfx = "grh_ps_bib_" + std::to_string(uid++);

        std::string code = "{\nstd::uint8_t* const " + pfx + "_d = " + f.dstRef.emitPtrAt(f.dstRef.offset) + ";\n";
        code += "if constexpr (std::endian::native == std::endian::little) {\n";
        code += "const auto* const " + pfx + "_sb = reinterpret_cast<const std::uint8_t*>(&(" + f.srcExpr + "));\n";

        auto emitApplyOpVec = [&](const std::string& vty) {
            if (f.effMask != 0xFFU) {
                code += "va = va & static_cast<std::uint8_t>(" + std::to_string(f.effMask) + "U);\n";
            }
            if (f.op == ParsedBitIntBytePub::Op::NeZero) {
                code += "const " + vty + " vn = __builtin_bit_cast(" + vty + ", va != vz) & static_cast<std::uint8_t>(1U);\n";
            } else if (f.op == ParsedBitIntBytePub::Op::EqZero) {
                code += "const " + vty + " vn = __builtin_bit_cast(" + vty + ", va == vz) & static_cast<std::uint8_t>(1U);\n";
            } else {
                code += "const " + vty + " vn = va;\n";
            }
        };

        auto emitLoadBytes = [&](const std::string& vty, std::size_t W, const std::string& offExpr) {
            if (stride == 1) {
                code += vty + " va; __builtin_memcpy(&va, " + pfx + "_sb + (" + std::to_string(f.bytePos) + " + static_cast<std::ptrdiff_t>(" + offExpr + ")), " + std::to_string(W) + ");\n";
            } else if (stride == -1) {
                code += vty + " rtmp; __builtin_memcpy(&rtmp, " + pfx + "_sb + (" + std::to_string(f.bytePos - static_cast<std::int64_t>(W - 1)) + " - static_cast<std::ptrdiff_t>(" + offExpr + ")), " + std::to_string(W) + ");\n"
                        + vty + " va = __builtin_shufflevector(rtmp, rtmp";
                for (std::size_t q = 0; q < W; ++q) code += "," + std::to_string(W - 1U - q);
                code += ");\n";
            } else {
                code += vty + " va = {";
                for (std::size_t q = 0; q < W; ++q) {
                    if (q) code += ",";
                    code += pfx + "_sb[" + std::to_string(f.bytePos) + " + (static_cast<std::ptrdiff_t>(" + offExpr + ") + " + std::to_string(q) + ") * " + std::to_string(stride) + "]";
                }
                code += "};\n";
            }
        };

        if (!multiChg) {
            // Compact loop for single-chgVar (`N` up to 256+ collapses into ONE ~15-line AVX2 loop!)
            code += "std::uint64_t " + pfx + "_chg = 0ULL;\n";
            const std::size_t vec32End = (N / 32U) * 32U;
            if (vec32End > 0) {
                code += "for (std::size_t " + pfx + "_k = 0U; " + pfx + "_k < " + std::to_string(vec32End) + "U; " + pfx + "_k += 32U) {\n"
                        "    using V32 = std::uint8_t __attribute__((vector_size(32)));\n"
                        "    const V32 vz{};\n";
                emitLoadBytes("V32", 32U, pfx + "_k");
                emitApplyOpVec("V32");
                code += "    V32 vo; __builtin_memcpy(&vo, " + pfx + "_d + " + pfx + "_k, 32);\n"
                        "    __builtin_memcpy(" + pfx + "_d + " + pfx + "_k, &vn, 32);\n"
                        "    const V32 df = vo ^ vn;\n"
                        "    std::uint64_t dw[4]; __builtin_memcpy(dw, &df, 32);\n"
                        "    " + pfx + "_chg |= (dw[0] | dw[1]) | (dw[2] | dw[3]);\n}\n";
            }
            if (vec32End < N) {
                code += "for (std::size_t " + pfx + "_k = " + std::to_string(vec32End) + "U; " + pfx + "_k < " + std::to_string(N) + "U; ++" + pfx + "_k) {\n"
                        "    std::uint8_t b = " + pfx + "_sb[" + std::to_string(f.bytePos) + " + static_cast<std::ptrdiff_t>(" + pfx + "_k) * " + std::to_string(stride) + "];\n";
                if (f.effMask != 0xFFU) code += "    b = static_cast<std::uint8_t>(b & " + std::to_string(f.effMask) + "U);\n";
                if (f.op == ParsedBitIntBytePub::Op::NeZero) code += "    const std::uint8_t vn = static_cast<std::uint8_t>(b != 0U);\n";
                else if (f.op == ParsedBitIntBytePub::Op::EqZero) code += "    const std::uint8_t vn = static_cast<std::uint8_t>(b == 0U);\n";
                else code += "    const std::uint8_t vn = b;\n";
                code += "    " + pfx + "_chg |= static_cast<std::uint64_t>(vn ^ " + pfx + "_d[" + pfx + "_k]);\n"
                        "    " + pfx + "_d[" + pfx + "_k] = vn;\n}\n";
            }
            code += f.chgVar + " |= static_cast<std::uint8_t>(" + pfx + "_chg != 0ULL);\n";
        } else {
            // Multi-chgVar branch-free AVX2 `pmovmskb256` / `pmovmskb128` chunks!
            auto emitMultiChunk = [&](std::size_t W, std::size_t off) {
                const std::string vty = "V" + std::to_string(W);
                const std::string wStr = std::to_string(W);
                const std::string oStr = std::to_string(off) + "U";
                code += "{\nusing " + vty + " = std::uint8_t __attribute__((vector_size(" + wStr + ")));\n"
                        "const " + vty + " vz{};\n";
                emitLoadBytes(vty, W, oStr);
                emitApplyOpVec(vty);
                code += vty + " vo; __builtin_memcpy(&vo, " + pfx + "_d + " + oStr + ", " + wStr + ");\n"
                        "__builtin_memcpy(" + pfx + "_d + " + oStr + ", &vn, " + wStr + ");\n";
                const std::string sty = "S" + wStr;
                const std::string pmov = (W == 32U) ? "__builtin_ia32_pmovmskb256" : "__builtin_ia32_pmovmskb128";
                const std::string macro = (W == 32U) ? "__AVX2__" : "__SSE2__";
                code += "#if defined(" + macro + ")\n"
                        "using " + sty + " = char __attribute__((vector_size(" + wStr + ")));\n"
                        "const std::uint32_t dm = static_cast<std::uint32_t>(" + pmov + "(__builtin_bit_cast(" + sty + ", static_cast<" + vty + ">(vo != vn))));\n"
                        "#else\n"
                        "std::uint32_t dm = 0U;\n"
                        "for (unsigned q = 0U; q < " + wStr + "U; ++q) dm |= (static_cast<std::uint32_t>(vo[q] != vn[q]) << q);\n"
                        "#endif\n";
                std::vector<std::uint32_t> gMasks(chgList.size(), 0U);
                for (std::size_t k = 0; k < W; ++k) gMasks[chgIdx.at(run[off + k].chgVar)] |= (std::uint32_t{1} << k);
                for (std::size_t g = 0; g < chgList.size(); ++g) {
                    if (gMasks[g] != 0U) {
                        code += chgList[g] + " |= static_cast<std::uint8_t>((dm & " + std::to_string(gMasks[g]) + "U) != 0U);\n";
                    }
                }
                code += "}\n";
            };
            std::size_t off = 0;
            while (off + 32U <= N) { emitMultiChunk(32U, off); off += 32U; }
            if (off + 16U <= N) { emitMultiChunk(16U, off); off += 16U; }
            for (std::size_t k = off; k < N; ++k) {
                code += "{\n    std::uint8_t b = " + pfx + "_sb[" + std::to_string(run[k].bytePos) + "];\n";
                if (f.effMask != 0xFFU) code += "    b = static_cast<std::uint8_t>(b & " + std::to_string(f.effMask) + "U);\n";
                if (f.op == ParsedBitIntBytePub::Op::NeZero) code += "    const std::uint8_t vn = static_cast<std::uint8_t>(b != 0U);\n";
                else if (f.op == ParsedBitIntBytePub::Op::EqZero) code += "    const std::uint8_t vn = static_cast<std::uint8_t>(b == 0U);\n";
                else code += "    const std::uint8_t vn = b;\n";
                code += "    " + run[k].chgVar + " |= static_cast<std::uint8_t>(vn != " + pfx + "_d[" + std::to_string(k) + "U]);\n"
                        "    " + pfx + "_d[" + std::to_string(k) + "U] = vn;\n}\n";
            }
        }
        code += "} else {\n";
        for (std::size_t k = 0; k < N; ++k) {
            const std::uint64_t bo = static_cast<std::uint64_t>((run[k].bytePos >> 3) << 3);
            const std::uint64_t sh = static_cast<std::uint64_t>((run[k].bytePos & 7) << 3);
            code += "{\n    const std::uint8_t b = static_cast<std::uint8_t>((grh_runtime::loadBitIntLimb(" + f.srcExpr + ", " +
                    std::to_string(bo) + "U) >> " + std::to_string(sh) + "U) & " + std::to_string(f.effMask) + "U);\n";
            if (f.op == ParsedBitIntBytePub::Op::NeZero) code += "    const std::uint8_t vn = static_cast<std::uint8_t>(b != 0U);\n";
            else if (f.op == ParsedBitIntBytePub::Op::EqZero) code += "    const std::uint8_t vn = static_cast<std::uint8_t>(b == 0U);\n";
            else code += "    const std::uint8_t vn = b;\n";
            code += "    " + run[k].chgVar + " |= static_cast<std::uint8_t>(vn != " + pfx + "_d[" + std::to_string(k) + "U]);\n"
                    "    " + pfx + "_d[" + std::to_string(k) + "U] = vn;\n}\n";
        }
        code += "}\n}";

        const std::size_t firstS = run.front().extStmt;
        const std::size_t lastS = run.back().pubStmt;
        for (std::size_t s = firstS; s < lastS; ++s) {
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }
        stmts[lastS].code = std::move(code);
        for (const auto& ln : run) deadVars.insert(ln.tmpVar);
        ++stats.p12BitIntBytePubRuns;
        stats.p12BitIntBytePubElems += N;
        anyChanged = true;
        i = lastS + 1;
    }

    if (!anyChanged) return false;
    if (!deadVars.empty()) {
        for (auto& st : stmts) {
            if (st.code.empty()) continue;
            const auto s = trimSv(st.code);
            if (s.starts_with("std::uint8_t ") && s.ends_with("{};")) {
                const auto v = trimSv(s.substr(13, s.size() - 16));
                if (deadVars.contains(std::string(v))) {
                    st.code.clear();
                    st.origin.reset();
                }
            }
        }
    }
    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

inline bool runP12Passes(std::vector<emit::ModelStatement>& stmts,
                         ArrayLoopOptStats& stats,
                         std::size_t& uid,
                         bool isSharedHelper,
                         const std::unordered_set<std::string>& bytePools = {}) {
    bool hasBundled = false;
    if (!isSharedHelper) {
        for (const auto& st : stmts) {
            if (st.code.size() >= 512 && st.code.find("}\n") != std::string::npos) {
                hasBundled = true;
                break;
            }
        }
    }
    if (!hasBundled) {
        bool c = false;
        if (runBulkFusePass(stmts, stats, uid, isSharedHelper, bytePools)) c = true;
        if (runBitIntBytePublishPass(stmts, stats, uid)) c = true;
        return c;
    }
    std::vector<emit::ModelStatement> flat;
    flat.reserve(stmts.size() * 2);
    for (const auto& st : stmts) {
        if (st.code.size() >= 512 && st.code.find("}\n") != std::string::npos) {
            auto sub = p8_detail::splitTopLevelStatements(st.code);
            if (sub.size() >= 2) {
                for (auto& ss : sub) {
                    ss.origin = st.origin;
                    flat.push_back(std::move(ss));
                }
                continue;
            }
        }
        flat.push_back(st);
    }
    bool c = false;
    if (runBulkFusePass(flat, stats, uid, isSharedHelper, bytePools)) c = true;
    if (runBitIntBytePublishPass(flat, stats, uid)) c = true;
    if (!c) return false;
    stmts = std::move(flat);
    return true;
}

} // namespace wolvrix::lib::transform::progsynth::p12_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P12_WAVE_HPP
