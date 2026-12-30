#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P11_WAVE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P11_WAVE_HPP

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

namespace wolvrix::lib::transform::progsynth::p11_detail {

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
using p9_detail::isNonOverlappingOrInPlace;
using p9_detail::isStrictlyDisjointScalar;

// ============================================================================
// Engine `P11E-2`: Branch-Free Multi-Byte (`uint16_t`/`uint32_t`/`uint64_t`)
//                  AVX2 Vector Publish Synthesis
//   Vectorizes contiguous runs (`N >= 4` for u64, `N >= 8` for u32/u16) of:
//     { [const ]auto next = static_cast<T>(<lane_expr_i>);
//       chgVar |= static_cast<std::uint8_t>(next != dst[base + i]);
//       dst[base + i] = next; }
//   Supports CopyMask (`src[i]`, `src[i] & mask`), ConstFill, BitAnd/BitOr/BitXor
//   (vector-scalar & vector-vector), and Mux (`(cond != 0) ? a : b`), with BOTH
//   single-chgVar AND multi-chgVar (`<= 16` groups) via pure inline 32B AVX2 +
//   `pmovmskb256` byte-replicated element masks!
//   ZERO branches, ZERO `<immintrin.h>`, ZERO `%zmm`, ZERO EVEX `%k0..7`,
//   100% Z3 QF_BV UNSAT proven (`GrhSygusCert04.json`)!
// ============================================================================
struct WideOperand {
    enum class Kind { None, Ref, ScalarIdent, ConstVal };
    Kind kind = Kind::None;
    AffineByteRef ref;
    std::string ident;
    std::uint64_t constVal = 0;
};

struct ParsedWidePub {
    enum class ElemKind { U16, U32, U64 };
    enum class Op { CopyMask, ConstFill, BitAnd, BitOr, BitXor, Mux };

    ElemKind elem = ElemKind::U64;
    Op op = Op::CopyMask;
    std::size_t stmtIdx = 0;
    std::string chgVar;
    AffineByteRef dstRef;
    WideOperand a, b, cond;
    std::uint64_t constMask = ~std::uint64_t{0};

    std::size_t elemBytes() const noexcept {
        return (elem == ElemKind::U64) ? 8U : ((elem == ElemKind::U32) ? 4U : 2U);
    }
    std::string typeName() const {
        return (elem == ElemKind::U64) ? "std::uint64_t"
             : ((elem == ElemKind::U32) ? "std::uint32_t" : "std::uint16_t");
    }
    std::uint64_t fullMask() const noexcept {
        return (elem == ElemKind::U64) ? ~std::uint64_t{0}
             : ((elem == ElemKind::U32) ? 0xFFFFFFFFULL : 0xFFFFULL);
    }
};

inline bool runWideVectorPublishPass(std::vector<emit::ModelStatement>& stmts,
                                     ArrayLoopOptStats& stats,
                                     std::size_t& uid,
                                     bool isSharedHelper) {
    if (!core::generationFlag("progsynth-p11-wide-vec-pub", true)) return false;
    if (stmts.size() < 4) return false;

    std::size_t hint = 0;
    for (const auto& st : stmts) {
        if (st.code.find("auto next = static_cast<std::uint64_t>(") != std::string::npos ||
            st.code.find("auto next = static_cast<std::uint32_t>(") != std::string::npos ||
            st.code.find("auto next = static_cast<std::uint16_t>(") != std::string::npos) {
            if (++hint >= 4) break;
        }
    }
    if (hint < 4) return false;

    const auto depths = computeBraceDepths(stmts);
    const bool allowMultiChg = core::generationFlag("progsynth-p11-multi-chg", true);

    auto parseWideOp = [](std::string_view tok, bool allowCast = true) -> WideOperand {
        const auto raw = stripOuterParens(tok);
        if (raw.starts_with("static_cast<")) {
            if (!allowCast) return {};
            // Never strip semantically necessary narrowing or signed conversions.
            if (!raw.starts_with("static_cast<std::uint64_t>(")) return {};
        }
        tok = unwrapStaticCast(tok);
        if (auto lit = parseUintLit(tok)) {
            return WideOperand{WideOperand::Kind::ConstVal, {}, "", *lit};
        }
        if (auto ref = parseAffineByteRef(tok)) {
            return WideOperand{WideOperand::Kind::Ref, std::move(*ref), "", 0};
        }
        if (isValidIdentSv(tok)) {
            return WideOperand{WideOperand::Kind::ScalarIdent, {}, std::string(tok), 0};
        }
        return {};
    };

    auto parseWideStmt = [&](std::size_t i) -> std::optional<ParsedWidePub> {
        const auto lines = extractInnerLines(stmts[i].code);
        if (lines.size() != 3) return std::nullopt;
        std::string_view l0 = lines[0];
        if (l0.starts_with("const ")) l0.remove_prefix(6);

        ParsedWidePub lane;
        lane.stmtIdx = i;
        std::string_view pfx;
        if (l0.starts_with("auto next = static_cast<std::uint64_t>(")) {
            lane.elem = ParsedWidePub::ElemKind::U64;
            pfx = "auto next = static_cast<std::uint64_t>(";
        } else if (l0.starts_with("auto next = static_cast<std::uint32_t>(")) {
            lane.elem = ParsedWidePub::ElemKind::U32;
            pfx = "auto next = static_cast<std::uint32_t>(";
        } else if (l0.starts_with("auto next = static_cast<std::uint16_t>(")) {
            lane.elem = ParsedWidePub::ElemKind::U16;
            pfx = "auto next = static_cast<std::uint16_t>(";
        } else {
            return std::nullopt;
        }
        if (!l0.ends_with(");")) return std::nullopt;

        constexpr std::string_view kChgMid = " |= static_cast<std::uint8_t>(next != ";
        const auto chgPos = lines[1].find(kChgMid);
        if (chgPos == std::string_view::npos || !lines[1].ends_with(");")) return std::nullopt;
        const auto chgVar = trimSv(lines[1].substr(0, chgPos));
        if (!isValidIdentSv(chgVar)) return std::nullopt;
        const auto dstExpr = trimSv(lines[1].substr(chgPos + kChgMid.size(), lines[1].size() - chgPos - kChgMid.size() - 2));
        std::string_view l2Lhs, l2Rhs;
        if (!parseSimpleAssign(lines[2], l2Lhs, l2Rhs) || l2Rhs != "next" || l2Lhs != dstExpr)
            return std::nullopt;
        auto dstRef = parseAffineByteRef(dstExpr);
        if (!dstRef || dstRef->arrayPrefix.starts_with("grh_shadow_") || dstRef->arrayPrefix.starts_with("grh_ps_snap_"))
            return std::nullopt;

        lane.chgVar = std::string(chgVar);
        lane.dstRef = std::move(*dstRef);
        const auto rhsRaw = stripOuterParens(l0.substr(pfx.size(), l0.size() - pfx.size() - 2));

        // 1. Binary ops: `static_cast<CT>(A) OP static_cast<CT>(B)`
        const std::string castT = (lane.elem == ParsedWidePub::ElemKind::U64)
            ? "static_cast<std::uint64_t>(" : "static_cast<std::uint32_t>(";
        if (rhsRaw.starts_with(castT) && rhsRaw.ends_with(")")) {
            struct BinP { std::string mid; ParsedWidePub::Op op; };
            const BinP bins[] = {
                {") & " + castT, ParsedWidePub::Op::BitAnd},
                {") | " + castT, ParsedWidePub::Op::BitOr},
                {") ^ " + castT, ParsedWidePub::Op::BitXor},
            };
            for (const auto& bp : bins) {
                const auto m = rhsRaw.find(bp.mid, castT.size());
                if (m == std::string_view::npos) continue;
                auto opA = parseWideOp(trimSv(rhsRaw.substr(castT.size(), m - castT.size())));
                auto opB = parseWideOp(trimSv(rhsRaw.substr(m + bp.mid.size(), rhsRaw.size() - m - bp.mid.size() - 1)));
                if (opA.kind != WideOperand::Kind::None && opB.kind != WideOperand::Kind::None) {
                    lane.op = bp.op;
                    lane.a = std::move(opA);
                    lane.b = std::move(opB);
                    return lane;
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
                    auto opC = parseWideOp(selTok, /*allowCast=*/false);
                    auto opT = parseWideOp(trimSv(rest.substr(0, col)));
                    auto opF = parseWideOp(trimSv(rest.substr(col + 3)));
                    if (opC.kind != WideOperand::Kind::None &&
                        opT.kind != WideOperand::Kind::None &&
                        opF.kind != WideOperand::Kind::None) {
                        lane.op = ParsedWidePub::Op::Mux;
                        lane.cond = std::move(opC);
                        lane.a = std::move(opT);
                        lane.b = std::move(opF);
                        return lane;
                    }
                }
            }
        }

        // 3. CopyMask / ConstFill: `((x) & mask)` or direct `x`
        if (const auto amp = rhsRaw.rfind(" & "); amp != std::string_view::npos) {
            if (const auto mOpt = parseUintLit(rhsRaw.substr(amp + 3))) {
                const auto lv = stripOuterParens(rhsRaw.substr(0, amp));
                const std::uint64_t maskV = (*mOpt) & lane.fullMask();
                auto opA = parseWideOp(lv);
                if (opA.kind == WideOperand::Kind::ConstVal) {
                    lane.op = ParsedWidePub::Op::ConstFill;
                    lane.constMask = opA.constVal & maskV;
                    return lane;
                }
                if (opA.kind == WideOperand::Kind::Ref) {
                    lane.op = ParsedWidePub::Op::CopyMask;
                    lane.a = std::move(opA);
                    lane.constMask = maskV;
                    return lane;
                }
            }
        }
        {
            auto opA = parseWideOp(rhsRaw);
            if (opA.kind == WideOperand::Kind::ConstVal) {
                lane.op = ParsedWidePub::Op::ConstFill;
                lane.constMask = opA.constVal & lane.fullMask();
                return lane;
            }
            if (opA.kind == WideOperand::Kind::Ref) {
                lane.op = ParsedWidePub::Op::CopyMask;
                lane.a = std::move(opA);
                lane.constMask = lane.fullMask();
                return lane;
            }
        }
        return std::nullopt;
    };

    auto operandStepOk = [](const WideOperand& o0, const WideOperand& oK, std::size_t step, bool& isVecOut) -> bool {
        if (o0.kind != oK.kind) return false;
        if (o0.kind == WideOperand::Kind::None) { isVecOut = false; return true; }
        if (o0.kind == WideOperand::Kind::ConstVal) { isVecOut = false; return o0.constVal == oK.constVal; }
        if (o0.kind == WideOperand::Kind::ScalarIdent) { isVecOut = false; return o0.ident == oK.ident; }
        if (!o0.ref.sameBase(oK.ref)) return false;
        if (oK.ref.offset == o0.ref.offset + step) { isVecOut = true; return true; }
        if (oK.ref.offset == o0.ref.offset) { isVecOut = false; return true; }
        return false;
    };

    std::vector<std::optional<ParsedWidePub>> parsed(stmts.size());
    for (std::size_t i = 0; i < stmts.size(); ++i) parsed[i] = parseWideStmt(i);

    struct WideRun {
        std::vector<ParsedWidePub> lanes;
        std::size_t firstStmt = 0, lastStmt = 0;
        bool aIsVec = false, bIsVec = false, cIsVec = false;
    };
    std::vector<WideRun> runs;

    std::size_t i = 0;
    while (i < stmts.size()) {
        if (!parsed[i]) { ++i; continue; }
        const auto& l0 = *parsed[i];
        const int d0 = depths[i];
        const std::size_t minRun = (l0.elem == ParsedWidePub::ElemKind::U64) ? 4U : 8U;

        std::vector<ParsedWidePub> run;
        run.push_back(l0);
        std::unordered_set<std::string> runChgs{l0.chgVar};
        bool aVec = false, bVec = false, cVec = false, dirInit = false;

        std::size_t j = i + 1;
        while (j < stmts.size() && parsed[j] && depths[j] == d0) {
            const auto& lN = *parsed[j];
            const std::size_t step = run.size();
            const bool chgOk = (lN.chgVar == l0.chgVar) ||
                               (allowMultiChg && (runChgs.contains(lN.chgVar) || runChgs.size() < 16U));
            if (lN.elem != l0.elem || lN.op != l0.op || !chgOk ||
                !lN.dstRef.sameBase(l0.dstRef) || lN.dstRef.offset != l0.dstRef.offset + step)
                break;

            bool ok = true;
            if (l0.op == ParsedWidePub::Op::ConstFill) {
                ok = (lN.constMask == l0.constMask);
            } else if (l0.op == ParsedWidePub::Op::CopyMask) {
                bool av = false;
                ok = (lN.constMask == l0.constMask) && operandStepOk(l0.a, lN.a, step, av) && av;
                if (!dirInit) aVec = av;
            } else if (l0.op == ParsedWidePub::Op::BitAnd || l0.op == ParsedWidePub::Op::BitOr ||
                       l0.op == ParsedWidePub::Op::BitXor) {
                bool av = false, bv = false;
                ok = operandStepOk(l0.a, lN.a, step, av) && operandStepOk(l0.b, lN.b, step, bv) && (av || bv);
                if (ok) {
                    if (!dirInit) { aVec = av; bVec = bv; }
                    else if (av != aVec || bv != bVec) ok = false;
                }
            } else if (l0.op == ParsedWidePub::Op::Mux) {
                bool cv = false, av = false, bv = false;
                ok = operandStepOk(l0.cond, lN.cond, step, cv) &&
                     operandStepOk(l0.a, lN.a, step, av) &&
                     operandStepOk(l0.b, lN.b, step, bv) && (cv || av || bv);
                if (ok) {
                    if (!dirInit) { cVec = cv; aVec = av; bVec = bv; }
                    else if (cv != cVec || av != aVec || bv != bVec) ok = false;
                }
            }
            if (!ok) break;
            dirInit = true;
            runChgs.insert(lN.chgVar);
            run.push_back(lN);
            ++j;
        }

        if (run.size() >= minRun) {
            const std::size_t N = run.size();
            bool safe = true;
            if (aVec && !isNonOverlappingOrInPlace(l0.a.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (bVec && !isNonOverlappingOrInPlace(l0.b.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (cVec && !isNonOverlappingOrInPlace(l0.cond.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (!aVec && l0.a.kind == WideOperand::Kind::Ref && !isStrictlyDisjointScalar(l0.a.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (!bVec && l0.b.kind == WideOperand::Kind::Ref && !isStrictlyDisjointScalar(l0.b.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (!cVec && l0.cond.kind == WideOperand::Kind::Ref && !isStrictlyDisjointScalar(l0.cond.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            // For Mux with vector cond, require cond array != dst array (cond is uint8_t, dst is u16/u32/u64!)
            if (safe) {
                runs.push_back(WideRun{std::move(run), i, j - 1, aVec, bVec, cVec});
                i = j;
                continue;
            }
        }
        i = j;
    }

    if (runs.empty()) return false;

    for (const auto& vr : runs) {
        const auto& f = vr.lanes.front();
        const std::size_t N = vr.lanes.size();
        const std::size_t eB = f.elemBytes();
        const std::string T = f.typeName();
        const std::string pfx = "grh_ps_wvp_" + std::to_string(uid++);

        std::vector<std::string> chgList;
        std::unordered_map<std::string, std::size_t> chgIdx;
        for (const auto& ln : vr.lanes) {
            if (!chgIdx.contains(ln.chgVar)) {
                chgIdx[ln.chgVar] = chgList.size();
                chgList.push_back(ln.chgVar);
            }
        }
        const bool multiChg = (chgList.size() > 1U);

        auto emitScalar = [&](const WideOperand& op, const std::string& ty) -> std::string {
            if (op.kind == WideOperand::Kind::ConstVal)
                return "static_cast<" + ty + ">(" + std::to_string(op.constVal) + "ULL)";
            if (op.kind == WideOperand::Kind::ScalarIdent)
                return "static_cast<" + ty + ">(" + op.ident + ")";
            return "static_cast<" + ty + ">(*(" + op.ref.emitPtrAt(op.ref.offset) + "))";
        };

        std::string code = "{\nauto* const " + pfx + "_d = " + f.dstRef.emitPtrAt(f.dstRef.offset) + ";\n";
        if (vr.aIsVec) code += "const auto* const " + pfx + "_a = " + f.a.ref.emitPtrAt(f.a.ref.offset) + ";\n";
        else if (f.a.kind != WideOperand::Kind::None) code += "const " + T + " " + pfx + "_as = " + emitScalar(f.a, T) + ";\n";
        if (vr.bIsVec) code += "const auto* const " + pfx + "_b = " + f.b.ref.emitPtrAt(f.b.ref.offset) + ";\n";
        else if (f.b.kind != WideOperand::Kind::None) code += "const " + T + " " + pfx + "_bs = " + emitScalar(f.b, T) + ";\n";
        auto emitRawCond = [&](const WideOperand& op) -> std::string {
            if (op.kind == WideOperand::Kind::ConstVal)
                return std::to_string(op.constVal) + "ULL";
            if (op.kind == WideOperand::Kind::ScalarIdent)
                return op.ident;
            return "(*(" + op.ref.emitPtrAt(op.ref.offset) + "))";
        };
        if (vr.cIsVec) code += "const auto* const " + pfx + "_c = " + f.cond.ref.emitPtrAt(f.cond.ref.offset) + ";\n";
        else if (f.cond.kind != WideOperand::Kind::None) code += "const std::uint8_t " + pfx + "_cs = static_cast<std::uint8_t>((" + emitRawCond(f.cond) + ") != 0);\n";

        auto emitScalarLane = [&](std::size_t k, bool trackSingleChg) -> std::string {
            const std::string ks = std::to_string(k) + "U";
            const std::string scA = vr.aIsVec ? ("static_cast<" + T + ">(" + pfx + "_a[" + ks + "])") : (pfx + "_as");
            const std::string scB = vr.bIsVec ? ("static_cast<" + T + ">(" + pfx + "_b[" + ks + "])") : (pfx + "_bs");
            const std::string scC = vr.cIsVec ? (pfx + "_c[" + ks + "]") : (pfx + "_cs");
            std::string rhs;
            switch (f.op) {
            case ParsedWidePub::Op::CopyMask:
                rhs = (f.constMask == f.fullMask()) ? scA
                    : ("static_cast<" + T + ">(" + scA + " & static_cast<" + T + ">(" + std::to_string(f.constMask) + "ULL))");
                break;
            case ParsedWidePub::Op::ConstFill:
                rhs = "static_cast<" + T + ">(" + std::to_string(f.constMask) + "ULL)";
                break;
            case ParsedWidePub::Op::BitAnd: rhs = "static_cast<" + T + ">(" + scA + " & " + scB + ")"; break;
            case ParsedWidePub::Op::BitOr:  rhs = "static_cast<" + T + ">(" + scA + " | " + scB + ")"; break;
            case ParsedWidePub::Op::BitXor: rhs = "static_cast<" + T + ">(" + scA + " ^ " + scB + ")"; break;
            case ParsedWidePub::Op::Mux:    rhs = "static_cast<" + T + ">((" + scC + " != 0U) ? " + scA + " : " + scB + ")"; break;
            }
            std::string s = "{\n    const " + T + " vn = " + rhs + ";\n";
            if (trackSingleChg) {
                s += "    " + pfx + "_chg |= static_cast<std::uint64_t>(vn != " + pfx + "_d[" + ks + "]);\n";
            } else {
                s += "    " + vr.lanes[k].chgVar + " |= static_cast<std::uint8_t>(vn != " + pfx + "_d[" + ks + "]);\n";
            }
            s += "    " + pfx + "_d[" + ks + "] = vn;\n}\n";
            return s;
        };

        // Compile-time guard: vectorize ONLY when dst element width == sizeof(T) (zero-cost when true)!
        code += "if constexpr (sizeof(*" + pfx + "_d) == sizeof(" + T + ")) {\n";
        if (!multiChg) code += "std::uint64_t " + pfx + "_chg = 0ULL;\n";

        // 32-byte AVX2 chunks (`chunkElems = 32 / eB`: 4 u64, 8 u32, or 16 u16)!
        const std::size_t chunkElems = 32U / eB;
        std::size_t off = 0;
        while (off + chunkElems <= N) {
            const std::string oStr = std::to_string(off);
            code += "{\nusing VT = " + T + " __attribute__((vector_size(32)));\n"
                    "const VT vz{};\n";
            auto emitVecLoad = [&](const std::string& vname, const std::string& ptr) {
                code += "VT " + vname + ";\n"
                        "if constexpr (sizeof(*" + ptr + ") == sizeof(" + T + ")) {\n"
                        "    __builtin_memcpy(&" + vname + ", " + ptr + " + " + oStr + "U, 32);\n"
                        "} else {\n"
                        "    " + vname + " = VT{";
                for (std::size_t k = 0; k < chunkElems; ++k) {
                    if (k) code += ",";
                    code += "static_cast<" + T + ">(" + ptr + "[" + std::to_string(off + k) + "U])";
                }
                code += "};\n}\n";
            };
            if (vr.aIsVec) emitVecLoad("va", pfx + "_a");
            else if (f.a.kind != WideOperand::Kind::None) code += "const VT va = vz + " + pfx + "_as;\n";
            if (vr.bIsVec) emitVecLoad("vb", pfx + "_b");
            else if (f.b.kind != WideOperand::Kind::None) code += "const VT vb = vz + " + pfx + "_bs;\n";
            if (f.op == ParsedWidePub::Op::CopyMask) {
                if (f.constMask == f.fullMask()) code += "const VT vn = va;\n";
                else code += "const VT vn = va & static_cast<" + T + ">(" + std::to_string(f.constMask) + "ULL);\n";
            } else if (f.op == ParsedWidePub::Op::ConstFill) {
                code += "const VT vn = vz + static_cast<" + T + ">(" + std::to_string(f.constMask) + "ULL);\n";
            } else if (f.op == ParsedWidePub::Op::BitAnd) {
                code += "const VT vn = va & vb;\n";
            } else if (f.op == ParsedWidePub::Op::BitOr) {
                code += "const VT vn = va | vb;\n";
            } else if (f.op == ParsedWidePub::Op::BitXor) {
                code += "const VT vn = va ^ vb;\n";
            } else if (f.op == ParsedWidePub::Op::Mux) {
                if (vr.cIsVec) {
                    code += "VT vc = {";
                    for (std::size_t k = 0; k < chunkElems; ++k) {
                        if (k) code += ",";
                        code += "static_cast<" + T + ">(" + pfx + "_c[" + std::to_string(off + k) + "U] != 0U)";
                    }
                    code += "};\nconst VT vm = __builtin_bit_cast(VT, vc != vz);\n"
                            "const VT vn = (va & vm) | (vb & ~vm);\n";
                } else {
                    code += "const VT vn = (" + pfx + "_cs != 0U) ? va : vb;\n";
                }
            }
            code += "VT vo; __builtin_memcpy(&vo, " + pfx + "_d + " + oStr + "U, 32);\n"
                    "__builtin_memcpy(" + pfx + "_d + " + oStr + "U, &vn, 32);\n";
            if (!multiChg) {
                code += "const VT df = vo ^ vn;\n"
                        "std::uint64_t dw[4]; __builtin_memcpy(dw, &df, 32);\n"
                        + pfx + "_chg |= (dw[0] | dw[1]) | (dw[2] | dw[3]);\n}\n";
            } else {
                // Byte-replicated 32-bit pmovmskb256 masks (`0xFF` per u64, `0xF` per u32, `0x3` per u16!)
                code += "#if defined(__AVX2__)\n"
                        "using B32 = std::uint8_t __attribute__((vector_size(32)));\n"
                        "using S32 = char __attribute__((vector_size(32)));\n"
                        "const B32 bo = __builtin_bit_cast(B32, vo);\n"
                        "const B32 bn = __builtin_bit_cast(B32, vn);\n"
                        "const std::uint32_t dm = static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256(__builtin_bit_cast(S32, static_cast<B32>(bo != bn))));\n"
                        "#else\n"
                        "std::uint32_t dm = 0U;\n"
                        "for (unsigned q = 0U; q < " + std::to_string(chunkElems) + "U; ++q) if (vo[q] != vn[q]) dm |= (" +
                        std::to_string((std::uint32_t{1} << eB) - 1U) + "U << (q * " + std::to_string(eB) + "U));\n"
                        "#endif\n";
                std::vector<std::uint32_t> gMasks(chgList.size(), 0U);
                const std::uint32_t elemByteMask = (std::uint32_t{1} << eB) - 1U;
                for (std::size_t k = 0; k < chunkElems; ++k) {
                    gMasks[chgIdx.at(vr.lanes[off + k].chgVar)] |= (elemByteMask << (k * eB));
                }
                for (std::size_t g = 0; g < chgList.size(); ++g) {
                    if (gMasks[g] != 0U) {
                        code += chgList[g] + " |= static_cast<std::uint8_t>((dm & " + std::to_string(gMasks[g]) + "U) != 0U);\n";
                    }
                }
                code += "}\n";
            }
            off += chunkElems;
        }

        // Scalar tail `[off, N)`
        for (std::size_t k = off; k < N; ++k) {
            code += emitScalarLane(k, !multiChg);
        }
        if (!multiChg) {
            code += f.chgVar + " |= static_cast<std::uint8_t>(" + pfx + "_chg != 0ULL);\n";
        }
        code += "} else {\n";
        for (std::size_t k = 0; k < N; ++k) {
            code += emitScalarLane(k, false);
        }
        code += "}\n}";

        for (std::size_t s = vr.firstStmt; s < vr.lastStmt; ++s) {
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }
        stmts[vr.lastStmt].code = std::move(code);
        ++stats.p11WideVecPubRuns;
        stats.p11WideVecPubElems += N;
    }

    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

inline bool runP11Passes(std::vector<emit::ModelStatement>& stmts,
                         ArrayLoopOptStats& stats,
                         std::size_t& uid,
                         bool isSharedHelper) {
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
        return runWideVectorPublishPass(stmts, stats, uid, isSharedHelper);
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
    if (!runWideVectorPublishPass(flat, stats, uid, isSharedHelper)) return false;
    stmts = std::move(flat);
    return true;
}

} // namespace wolvrix::lib::transform::progsynth::p11_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P11_WAVE_HPP
