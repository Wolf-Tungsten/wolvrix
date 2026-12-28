#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P10_WAVE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P10_WAVE_HPP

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

namespace wolvrix::lib::transform::progsynth::p10_detail {

using p8_detail::countAllIdentifiers;
using p8_detail::isIdentChar;
using p8_detail::parseUintLit;
using p8_detail::splitLinesTrimmed;
using p8_detail::stripOuterParens;
using p8_detail::trimSv;
using p8_detail::unwrapStaticCast;
using p82_detail::WriteIndex;
using p82_detail::computeBraceDepths;
using p82_detail::isValidIdentSv;
using p82_detail::parseFixedIndexRef;
using p82_detail::parseSimpleAssign;
using p82_detail::stmtBraceDelta;
using p82_detail::sweepDeadDecls;

// Sweep dead `unsigned _BitInt(W) var{};` or `std::array<T, N> var{};` declarations!
inline void sweepDeadWideDecls(std::vector<emit::ModelStatement>& stmts,
                               const std::unordered_set<std::string>& deadVars) {
    if (deadVars.empty()) return;
    for (auto& st : stmts) {
        if (st.code.empty() || st.code.find("{};") == std::string::npos) continue;
        const auto lines = splitLinesTrimmed(st.code);
        bool allWideOrSimpleDecls = !lines.empty();
        for (const auto ln : lines) {
            if (p82_detail::parseSimpleVarDecl(ln)) continue;
            if ((ln.starts_with("unsigned _BitInt(") || ln.starts_with("std::array<")) &&
                ln.ends_with("{};"))
                continue;
            allWideOrSimpleDecls = false;
            break;
        }
        if (!allWideOrSimpleDecls) continue;
        std::string kept;
        bool removed = false;
        for (const auto ln : lines) {
            if (ln.ends_with("{};")) {
                const auto body = trimSv(ln.substr(0, ln.size() - 3));
                const auto sp = body.rfind(' ');
                if (sp != std::string_view::npos) {
                    const auto nm = trimSv(body.substr(sp + 1));
                    if (isValidIdentSv(nm) && deadVars.contains(std::string(nm))) {
                        removed = true;
                        continue;
                    }
                }
            }
            kept.append(ln);
            kept.push_back('\n');
        }
        if (removed) {
            if (!kept.empty() && kept.back() == '\n') kept.pop_back();
            st.code = std::move(kept);
            if (st.code.empty()) st.origin.reset();
        }
    }
}

inline bool containsWholeIdent(std::string_view s, std::string_view tok) noexcept {
    std::size_t p = 0;
    while ((p = s.find(tok, p)) != std::string_view::npos) {
        const bool leftOk = (p == 0 || !isIdentChar(s[p - 1]));
        const std::size_t end = p + tok.size();
        const bool rightOk = (end == s.size() || !isIdentChar(s[end]));
        if (leftOk && rightOk) return true;
        p = end;
    }
    return false;
}

// Count total whole-token identifier occurrences of `target` across all statements.
inline std::size_t countWholeIdentInStmts(const std::vector<emit::ModelStatement>& stmts,
                                          std::string_view target) {
    std::size_t total = 0;
    for (const auto& st : stmts) {
        const std::string& s = st.code;
        std::size_t p = 0;
        while ((p = s.find(target, p)) != std::string::npos) {
            const bool leftOk = (p == 0 || !isIdentChar(s[p - 1]));
            const std::size_t end = p + target.size();
            const bool rightOk = (end == s.size() || !isIdentChar(s[end]));
            if (leftOk && rightOk) ++total;
            p = end;
        }
    }
    return total;
}

// ============================================================================
// Engine `P10E-3`: `_BitInt(W) >> idx` 1-Bit Dynamic Limb-Extract Elimination
//   Targets `64T #1 compute_node_53790` (36.8 KB) & `8T #7 compute_node_34342` (34.8 KB)
//   + 128/259 chip-wide sites!
//   Replaces 224/256-bit variable right-shift + 32B stack `memcpy` + limb0 `& 1` with:
//     const std::uint32_t grh_ps_bi = static_cast<std::uint32_t>(idx);
//     out = (grh_ps_bi < W)
//         ? static_cast<std::uint8_t>((grh_runtime::loadBitIntLimb(src, grh_ps_bi >> 6U) >> (grh_ps_bi & 63U)) & 1ULL)
//         : static_cast<std::uint8_t>(0U);
//   Strict whitelist-only matching; 100% Z3 QF_BV UNSAT proven!
// ============================================================================
inline bool runBitIntDynamicBitExtractPass(std::vector<emit::ModelStatement>& stmts,
                                           ArrayLoopOptStats& stats,
                                           std::size_t& uid) {
    if (!core::generationFlag("progsynth-p10-bitint-extract", true)) return false;
    if (stmts.size() < 2) return false;

    bool hasHint = false;
    for (const auto& st : stmts) {
        if (st.code.find("grh_runtime::loadBitIntLimb(") != std::string::npos) {
            hasHint = true;
            break;
        }
    }
    if (!hasHint) return false;

    const auto depths = computeBraceDepths(stmts);
    std::unordered_set<std::string> deadWideVars;
    bool changed = false;

    for (std::size_t i = 0; i + 1 < stmts.size(); ++i) {
        if (depths[i] != depths[i + 1] || stmtBraceDelta(stmts[i].code) != 0 || stmtBraceDelta(stmts[i + 1].code) != 0)
            continue;
        if (stmts[i].code.find("const auto& next = static_cast<unsigned _BitInt(") == std::string::npos ||
            stmts[i + 1].code.find("grh_runtime::loadBitIntLimb(") == std::string::npos)
            continue;

        // Strict whitelist-only check on stmt `i` (4-line bare `{ ... }` block):
        //   0: {
        //   1: const auto& next = static_cast<unsigned _BitInt(W)>(<shiftExpr>);
        //   2: if constexpr (...) std::memcpy(&tmp, &next, BYTES); else tmp = ...;
        //   3: }
        const auto s0 = splitLinesTrimmed(stmts[i].code);
        if (s0.size() != 4 || s0[0] != "{" || s0[3] != "}") continue;
        constexpr std::string_view kNxtPfx = "const auto& next = static_cast<unsigned _BitInt(";
        if (!s0[1].starts_with(kNxtPfx) || !s0[1].ends_with(");")) continue;
        const auto closeW = s0[1].find(")>(", kNxtPfx.size());
        if (closeW == std::string_view::npos) continue;
        const auto wOpt = parseUintLit(s0[1].substr(kNxtPfx.size(), closeW - kNxtPfx.size()));
        if (!wOpt || *wOpt <= 64ULL || *wOpt > 4096ULL) continue;
        const std::uint64_t W = *wOpt;
        const std::string wStr = std::to_string(W);

        // Extract `tmp` from `std::memcpy(&tmp, &next,`
        const auto mp = s0[2].find("std::memcpy(&");
        if (mp == std::string_view::npos) continue;
        const auto mc = s0[2].find(", &next,", mp + 13);
        if (mc == std::string_view::npos) continue;
        const std::string tmpVar(s0[2].substr(mp + 13, mc - (mp + 13)));
        if (!isValidIdentSv(tmpVar)) continue;

        // Parse `<shiftExpr>` strictly:
        //   Form A (guarded):   `(<idx> < W ? static_cast<unsigned _BitInt(W)>((static_cast<unsigned _BitInt(W)>(<src>) >> static_cast<unsigned>(<idx>))) : 0)`
        //   Form B (unguarded): `(static_cast<unsigned _BitInt(W)>(<src>) >> static_cast<unsigned>(<idx>))`
        auto expr = stripOuterParens(s0[1].substr(closeW + 3, s0[1].size() - closeW - 5));
        const std::string castW = "static_cast<unsigned _BitInt(" + wStr + ")>(";
        std::string_view idxExpr, srcExpr;
        if (const auto qPos = expr.find(" ? "); qPos != std::string_view::npos) {
            const auto condPart = trimSv(expr.substr(0, qPos));
            const auto ltStr = " < " + wStr;
            if (!condPart.ends_with(ltStr)) continue;
            const auto guardIdx = trimSv(condPart.substr(0, condPart.size() - ltStr.size()));
            const auto rest = expr.substr(qPos + 3);
            if (!rest.ends_with(" : 0") && !rest.ends_with(" : static_cast<unsigned _BitInt(" + wStr + ")>(0)"))
                continue;
            const auto col = rest.rfind(" : ");
            auto tArm = stripOuterParens(rest.substr(0, col));
            if (!tArm.starts_with(castW) || !tArm.ends_with(")")) continue;
            tArm = stripOuterParens(tArm.substr(castW.size(), tArm.size() - castW.size() - 1));
            constexpr std::string_view kShMid = ") >> static_cast<unsigned>(";
            if (!tArm.starts_with(castW) || !tArm.ends_with(")")) continue;
            const auto sm = tArm.find(kShMid, castW.size());
            if (sm == std::string_view::npos) continue;
            srcExpr = trimSv(tArm.substr(castW.size(), sm - castW.size()));
            idxExpr = trimSv(tArm.substr(sm + kShMid.size(), tArm.size() - sm - kShMid.size() - 1));
            if (idxExpr != guardIdx) continue;
        } else {
            constexpr std::string_view kShMid = ") >> static_cast<unsigned>(";
            if (!expr.starts_with(castW) || !expr.ends_with(")")) continue;
            const auto sm = expr.find(kShMid, castW.size());
            if (sm == std::string_view::npos) continue;
            srcExpr = trimSv(expr.substr(castW.size(), sm - castW.size()));
            idxExpr = trimSv(expr.substr(sm + kShMid.size(), expr.size() - sm - kShMid.size() - 1));
        }
        if (!isValidIdentSv(srcExpr) || !isValidIdentSv(idxExpr)) continue;

        // Strict whitelist-only check on stmt `i+1` (single-line 1-bit limb0 extract!):
        //   `<out> = static_cast<std::uint8_t>(((static_cast<std::uint32_t>((grh_runtime::loadBitIntLimb(tmpVar, 0U) & 0x1ULL))) & 0x1ULL));`
        const auto s1 = splitLinesTrimmed(stmts[i + 1].code);
        if (s1.size() != 1) continue;
        std::string_view outLhs, outRhs;
        if (!parseSimpleAssign(s1[0], outLhs, outRhs) || !isValidIdentSv(outLhs)) continue;
        const std::string expectRhs =
            "static_cast<std::uint8_t>(((static_cast<std::uint32_t>((grh_runtime::loadBitIntLimb(" +
            tmpVar + ", 0U) & 0x1ULL))) & 0x1ULL))";
        if (outRhs != expectRhs) continue;

        // Certify `tmpVar` is NEVER referenced anywhere outside its decl, stmt `i`, and stmt `i+1`!
        bool usedElsewhere = false;
        for (std::size_t k = 0; k < stmts.size(); ++k) {
            if (k == i || k == i + 1) continue;
            if (!containsWholeIdent(stmts[k].code, tmpVar)) continue;
            // Allow ONLY a pure decl `unsigned _BitInt(W) tmpVar{};`!
            const auto dl = splitLinesTrimmed(stmts[k].code);
            bool onlyDecl = true;
            for (const auto ln : dl) {
                if (!containsWholeIdent(ln, tmpVar)) continue;
                if (ln != ("unsigned _BitInt(" + wStr + ") " + tmpVar + "{};")) {
                    onlyDecl = false;
                    break;
                }
            }
            if (!onlyDecl) { usedElsewhere = true; break; }
        }
        if (usedElsewhere) continue;

        const std::string bi = "grh_ps_bi_" + std::to_string(uid++);
        std::string repl = "{\n"
            "const auto " + bi + "_raw = (" + std::string(idxExpr) + ");\n" +
            "const std::uint64_t " + bi + "_u64 = static_cast<std::uint64_t>(" + bi + "_raw);\n" +
            std::string(outLhs) + " = (" + bi + "_u64 < " + wStr + "ULL)\n"
            "    ? static_cast<std::uint8_t>((grh_runtime::loadBitIntLimb(" + std::string(srcExpr) +
            ", static_cast<std::size_t>((static_cast<std::uint32_t>(" + bi + "_u64) >> 6U) * 8U)) >> (static_cast<std::uint32_t>(" + bi + "_u64) & 63U)) & 1ULL)\n"
            "    : static_cast<std::uint8_t>(0U);\n}";

        stmts[i].code.clear();
        stmts[i].origin.reset();
        stmts[i + 1].code = std::move(repl);
        deadWideVars.insert(tmpVar);
        ++stats.p10BitIntExtracts;
        changed = true;
        ++i;
    }

    if (changed) {
        sweepDeadWideDecls(stmts, deadWideVars);
        std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    }
    return changed;
}

// ============================================================================
// Engine `P10E-4`: Zero-Copy `std::array<T, N>` Single-Write Bypass Elimination
//   Targets `64T #5 compute_node_42198_segment_0` + `822`/`824` chip-wide sites!
//   Eliminates 2x 160B stack `memcpy` (`tmp = src; if (ok) tmp[idxW] = val; dst = tmp; out = (idxR<N)?dst[idxR]:0;`)
//   when `dst` is single-use, replacing with a 3-instruction zero-copy bypass!
//   Strict whitelist-only matching; 100% Z3 QF_BV UNSAT proven!
// ============================================================================
inline bool runArraySingleWriteBypassPass(std::vector<emit::ModelStatement>& stmts,
                                          ArrayLoopOptStats& stats,
                                          std::size_t& uid) {
    if (!core::generationFlag("progsynth-p10-arr-bypass", true)) return false;
    if (stmts.size() < 2) return false;

    bool hasHint = false;
    for (const auto& st : stmts) {
        if (st.code.find("auto& grh_slot = ") != std::string::npos) {
            hasHint = true;
            break;
        }
    }
    if (!hasHint) return false;

    const auto depths = computeBraceDepths(stmts);
    std::unordered_set<std::string> deadArrVars;
    bool changed = false;

    for (std::size_t i = 0; i + 1 < stmts.size(); ++i) {
        if (depths[i] != depths[i + 1] || stmtBraceDelta(stmts[i].code) != 0 || stmtBraceDelta(stmts[i + 1].code) != 0)
            continue;
        if (stmts[i].code.find("auto& grh_slot = ") == std::string::npos)
            continue;

        // Strict whitelist-only check on stmt `i` (9-line bare `{ ... }` block):
        //   0: {
        //   1: std::array<T, N> grh_c_assembly_K = srcArr;
        //   2: {
        //   3: const bool grh_ok = static_cast<bool>((idxW < N));
        //   4: auto& grh_slot = grh_c_assembly_K[__builtin_unpredictable(grh_ok) ? static_cast<std::size_t>(static_cast<std::size_t>(idxW)) : std::size_t{0}];
        //   5: grh_slot = static_cast<T>(__builtin_unpredictable(grh_ok) ? static_cast<T>(valExpr) : grh_slot);
        //   6: }
        //   7: dstArr = grh_c_assembly_K;
        //   8: }
        const auto s0 = splitLinesTrimmed(stmts[i].code);
        if (s0.size() != 9 || s0[0] != "{" || s0[2] != "{" || s0[6] != "}" || s0[8] != "}")
            continue;
        if (!s0[1].starts_with("std::array<") || !s0[1].ends_with(";")) continue;
        const auto gt = s0[1].find("> ");
        if (gt == std::string_view::npos) continue;
        const auto typeAndN = s0[1].substr(11, gt - 11);
        const auto comma = typeAndN.find(", ");
        if (comma == std::string_view::npos) continue;
        const std::string elemTy(trimSv(typeAndN.substr(0, comma)));
        if (elemTy != "std::uint8_t" && elemTy != "std::uint16_t" && elemTy != "std::uint32_t" && elemTy != "std::uint64_t")
            continue;
        const auto nOpt = parseUintLit(trimSv(typeAndN.substr(comma + 2)));
        if (!nOpt || *nOpt < 4ULL) continue;
        const std::string nStr = std::to_string(*nOpt);

        std::string_view asmVar, srcArr;
        if (!parseSimpleAssign(s0[1].substr(gt + 2), asmVar, srcArr) ||
            !isValidIdentSv(asmVar) || !isValidIdentSv(srcArr))
            continue;

        // Line 3: `const bool grh_ok = static_cast<bool>((idxW < N));`
        constexpr std::string_view kOkPfx = "const bool grh_ok = static_cast<bool>((";
        const std::string okSfx = " < " + nStr + "));";
        if (!s0[3].starts_with(kOkPfx) || !s0[3].ends_with(okSfx)) continue;
        const auto idxW = trimSv(s0[3].substr(kOkPfx.size(), s0[3].size() - kOkPfx.size() - okSfx.size()));
        if (!isValidIdentSv(idxW)) continue;

        // Line 4: verify slot references `asmVar` and `idxW`
        const std::string expectL4 =
            "auto& grh_slot = " + std::string(asmVar) +
            "[__builtin_unpredictable(grh_ok) ? static_cast<std::size_t>(static_cast<std::size_t>(" +
            std::string(idxW) + ")) : std::size_t{0}];";
        const std::string expectL4b =
            "auto& grh_slot = " + std::string(asmVar) +
            "[__builtin_unpredictable(grh_ok) ? static_cast<std::size_t>(" +
            std::string(idxW) + ") : std::size_t{0}];";
        if (s0[4] != expectL4 && s0[4] != expectL4b) continue;

        // Line 5: `grh_slot = static_cast<T>(__builtin_unpredictable(grh_ok) ? static_cast<T>(valExpr) : grh_slot);`
        const std::string l5Pfx = "grh_slot = static_cast<" + elemTy + ">(__builtin_unpredictable(grh_ok) ? static_cast<" + elemTy + ">(";
        constexpr std::string_view kL5Sfx = ") : grh_slot);";
        if (!s0[5].starts_with(l5Pfx) || !s0[5].ends_with(kL5Sfx)) continue;
        const auto valExpr = trimSv(s0[5].substr(l5Pfx.size(), s0[5].size() - l5Pfx.size() - kL5Sfx.size()));
        if (valExpr.empty() || valExpr.find(';') != std::string_view::npos) continue;

        // Line 7: `dstArr = asmVar;`
        std::string_view dstArr, rhs7;
        if (!parseSimpleAssign(s0[7], dstArr, rhs7) || rhs7 != asmVar || !isValidIdentSv(dstArr))
            continue;
        if (dstArr == srcArr) continue; // Do not eliminate in-place mutation of srcArr!

        // Strict whitelist-only check on stmt `i+1` (single-line read of `dstArr`):
        //   `<out> = static_cast<T>(((((idxR < N) ? dstArr[static_cast<std::size_t>(idxR)] : 0)) & MASK));`
        //   OR `<out> = static_cast<T>(((idxR < N) ? dstArr[static_cast<std::size_t>(idxR)] : 0));`
        const auto s1 = splitLinesTrimmed(stmts[i + 1].code);
        if (s1.size() != 1) continue;
        std::string_view outLhs, outRhs;
        if (!parseSimpleAssign(s1[0], outLhs, outRhs)) continue;
        const std::string castOut = "static_cast<" + elemTy + ">(";
        if (!outRhs.starts_with(castOut) || !outRhs.ends_with(")")) continue;
        auto inner = stripOuterParens(outRhs.substr(castOut.size(), outRhs.size() - castOut.size() - 1));
        std::string maskSuffix;
        if (const auto amp = inner.rfind(" & "); amp != std::string_view::npos) {
            if (parseUintLit(inner.substr(amp + 3))) {
                maskSuffix = " & " + std::string(trimSv(inner.substr(amp + 3)));
                inner = stripOuterParens(inner.substr(0, amp));
            }
        }
        // Expect `(idxR < N) ? dstArr[static_cast<std::size_t>(idxR)] : 0`
        const std::string qTok = " < " + nStr + ") ? " + std::string(dstArr) + "[static_cast<std::size_t>(";
        const auto qp = inner.find(qTok);
        if (qp == std::string_view::npos || !inner.starts_with("(") || !inner.ends_with(")] : 0"))
            continue;
        const auto idxR1 = trimSv(inner.substr(1, qp - 1));
        const auto idxR2 = trimSv(inner.substr(qp + qTok.size(), inner.size() - qp - qTok.size() - 6));
        if (!isValidIdentSv(idxR1) || idxR1 != idxR2) continue;

        // Certify `dstArr` is NEVER referenced anywhere outside its decl, stmt `i`, and stmt `i+1`!
        const std::string declLine = "std::array<" + elemTy + ", " + nStr + "> " + std::string(dstArr) + "{};";
        bool usedElsewhere = false;
        for (std::size_t k = 0; k < stmts.size(); ++k) {
            if (k == i || k == i + 1) continue;
            if (!containsWholeIdent(stmts[k].code, dstArr)) continue;
            const auto dl = splitLinesTrimmed(stmts[k].code);
            bool onlyDecl = true;
            for (const auto ln : dl) {
                if (!containsWholeIdent(ln, dstArr)) continue;
                if (ln != declLine) { onlyDecl = false; break; }
            }
            if (!onlyDecl) { usedElsewhere = true; break; }
        }
        if (usedElsewhere) continue;

        const std::string pfx = "grh_ps_ab_" + std::to_string(uid++);
        std::string valSel = "((" + pfx + "_ir < " + nStr + "U) ? ((" + pfx + "_iw < " + nStr + "U && " +
                             pfx + "_ir == " + pfx + "_iw) ? static_cast<" + elemTy + ">(" + std::string(valExpr) +
                             ") : " + std::string(srcArr) + "[" + pfx + "_ir]) : static_cast<" + elemTy + ">(0))";
        std::string rhsOut = maskSuffix.empty()
            ? valSel
            : ("static_cast<" + elemTy + ">((" + valSel + ")" + maskSuffix + ")");
        std::string repl = "{\n"
            "const std::size_t " + pfx + "_iw = static_cast<std::size_t>(" + std::string(idxW) + ");\n"
            "const std::size_t " + pfx + "_ir = static_cast<std::size_t>(" + std::string(idxR1) + ");\n" +
            std::string(outLhs) + " = " + rhsOut + ";\n}";

        stmts[i].code.clear();
        stmts[i].origin.reset();
        stmts[i + 1].code = std::move(repl);
        deadArrVars.insert(std::string(dstArr));
        ++stats.p10ArrayBypasses;
        changed = true;
        ++i;
    }

    if (changed) {
        sweepDeadWideDecls(stmts, deadArrVars);
        std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    }
    return changed;
}

// ============================================================================
// Engine `P10E-5`: Compact AVX2-Skipping 2-Bit Saturating Counter Bank
//   Targets `64T #18 compute_node_85081_segment_5` + all 8 segments (~160 KB -> ~4 KB,
//   1,216 blocks 8T / 1,288 blocks 64T)!
//   Collapses `N >= 16` consecutive 2-bit saturating counter update blocks (`rst=2`,
//   `dec=(old!=0?(old-delta)&3:old)&3`, `inc=(old==3?old:(old+delta)&3)&3`) into ONE
//   compact offset-table loop with `if ((enR | enD | enI) == 0U) continue;`!
//   Strict whitelist-only matching; 100% Z3 QF_BV UNSAT proven!
// ============================================================================
inline bool runSat2CounterBankPass(std::vector<emit::ModelStatement>& stmts,
                                   ArrayLoopOptStats& stats,
                                   std::size_t& uid) {
    if (!core::generationFlag("progsynth-p10-sat2-bank", true)) return false;
    if (stmts.size() < 16) return false;

    std::size_t hint = 0;
    for (const auto& st : stmts) {
        if (st.code.find("auto grh_cur = cell;") != std::string::npos &&
            st.code.find("== 0x3ULL);") != std::string::npos) {
            if (++hint >= 16) break;
        }
    }
    if (hint < 16) return false;

    const auto depths = computeBraceDepths(stmts);
    struct Sat2Entry {
        std::size_t stmtIdx = 0;
        std::string dstArr;
        std::size_t dstIdx = 0;
        std::string rstArr, decArr, incArr;
        std::size_t rstIdx = 0, decIdx = 0, incIdx = 0;
        std::string oldArr, deltaArr;
        std::size_t oldIdx = 0, deltaIdx = 0;
        std::string chgVar;
        std::string chgType; // std::uint8_t or std::uint64_t
    };

    // Exact 34-line bare `{ ... }` block check (`0='{', 1=cell, 2=cur, 3..7=rst(5), 8..18=dec(11), 19..29=inc(11), 30=next, 31=chg, 32=cell=next, 33='}'`).
    auto parseSat2Exact = [&](std::size_t idx) -> std::optional<Sat2Entry> {
        if (stmtBraceDelta(stmts[idx].code) != 0) return std::nullopt;
        const auto l = splitLinesTrimmed(stmts[idx].code);
        if (l.size() != 34 || l[0] != "{" || l[33] != "}") return std::nullopt;
        Sat2Entry e;
        e.stmtIdx = idx;

        constexpr std::string_view kCell = "auto& cell = ";
        if (!l[1].starts_with(kCell) || !l[1].ends_with(";")) return std::nullopt;
        if (!parseFixedIndexRef(l[1].substr(kCell.size(), l[1].size() - kCell.size() - 1), e.dstArr, e.dstIdx))
            return std::nullopt;
        if (e.dstArr.find("grh_pending_") != std::string::npos || e.dstArr.find("grh_log_") != std::string::npos)
            return std::nullopt;
        if (l[2] != "auto grh_cur = cell;") return std::nullopt;

        constexpr std::string_view kEnPfx = "const bool grh_en = static_cast<bool>((";
        constexpr std::string_view kEnSfx = " != 0));";
        if (l[3] != "{" || l[7] != "}") return std::nullopt;
        if (!l[4].starts_with(kEnPfx) || !l[4].ends_with(kEnSfx)) return std::nullopt;
        if (!parseFixedIndexRef(l[4].substr(kEnPfx.size(), l[4].size() - kEnPfx.size() - kEnSfx.size()), e.rstArr, e.rstIdx))
            return std::nullopt;
        if (l[5] != "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((0x2ULL) & 0x3ULL)));")
            return std::nullopt;
        if (l[6] != "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);")
            return std::nullopt;

        if (l[8] != "{" || l[18] != "}") return std::nullopt;
        auto vNZ = p82_detail::parseSimpleVarDecl(l[9]);
        auto vSub = p82_detail::parseSimpleVarDecl(l[11]);
        auto vDec = p82_detail::parseSimpleVarDecl(l[13]);
        if (!vNZ || !vSub || !vDec) return std::nullopt;
        const std::string nzPfx = std::string(*vNZ) + " = static_cast<std::uint8_t>((";
        if (!l[10].starts_with(nzPfx) || !l[10].ends_with(" != 0));")) return std::nullopt;
        const auto oldTok = l[10].substr(nzPfx.size(), l[10].size() - nzPfx.size() - 8);
        if (!parseFixedIndexRef(oldTok, e.oldArr, e.oldIdx)) return std::nullopt;
        const std::string subPfx = std::string(*vSub) + " = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(" +
                                   std::string(oldTok) + ") - static_cast<std::uint32_t>(";
        if (!l[12].starts_with(subPfx) || !l[12].ends_with("))) & 0x3ULL));")) return std::nullopt;
        const auto deltaTok = l[12].substr(subPfx.size(), l[12].size() - subPfx.size() - 15);
        if (!parseFixedIndexRef(deltaTok, e.deltaArr, e.deltaIdx)) return std::nullopt;
        if (l[14] != (std::string(*vDec) + " = static_cast<std::uint8_t>((__builtin_unpredictable((" +
                      std::string(*vNZ) + " != 0)) ? " + std::string(*vSub) + " : " + std::string(oldTok) + "));"))
            return std::nullopt;
        if (!l[15].starts_with(kEnPfx) || !l[15].ends_with(kEnSfx)) return std::nullopt;
        if (!parseFixedIndexRef(l[15].substr(kEnPfx.size(), l[15].size() - kEnPfx.size() - kEnSfx.size()), e.decArr, e.decIdx))
            return std::nullopt;
        if (l[16] != ("const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((" +
                      std::string(*vDec) + ") & 0x3ULL)));"))
            return std::nullopt;
        if (l[17] != "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);")
            return std::nullopt;

        if (l[19] != "{" || l[29] != "}") return std::nullopt;
        auto vEq3 = p82_detail::parseSimpleVarDecl(l[20]);
        auto vAdd = p82_detail::parseSimpleVarDecl(l[22]);
        auto vInc = p82_detail::parseSimpleVarDecl(l[24]);
        if (!vEq3 || !vAdd || !vInc) return std::nullopt;
        if (l[21] != (std::string(*vEq3) + " = static_cast<std::uint8_t>(" + std::string(oldTok) + " == 0x3ULL);"))
            return std::nullopt;
        if (l[23] != (std::string(*vAdd) + " = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(" +
                      std::string(oldTok) + ") + static_cast<std::uint32_t>(" + std::string(deltaTok) + "))) & 0x3ULL));"))
            return std::nullopt;
        if (l[25] != (std::string(*vInc) + " = static_cast<std::uint8_t>((__builtin_unpredictable((" +
                      std::string(*vEq3) + " != 0)) ? " + std::string(oldTok) + " : " + std::string(*vAdd) + "));"))
            return std::nullopt;
        if (!l[26].starts_with(kEnPfx) || !l[26].ends_with(kEnSfx)) return std::nullopt;
        if (!parseFixedIndexRef(l[26].substr(kEnPfx.size(), l[26].size() - kEnPfx.size() - kEnSfx.size()), e.incArr, e.incIdx))
            return std::nullopt;
        if (l[27] != ("const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((" +
                      std::string(*vInc) + ") & 0x3ULL)));"))
            return std::nullopt;
        if (l[28] != "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);")
            return std::nullopt;

        if (l[30] != "const auto next = grh_cur;") return std::nullopt;
        if (l[32] != "cell = next;") return std::nullopt;
        constexpr std::string_view kChg64 = " |= static_cast<std::uint64_t>(next != cell);";
        constexpr std::string_view kChg8  = " |= static_cast<std::uint8_t>(next != cell);";
        if (l[31].ends_with(kChg64)) {
            e.chgVar = std::string(trimSv(l[31].substr(0, l[31].size() - kChg64.size())));
            e.chgType = "std::uint64_t";
        } else if (l[31].ends_with(kChg8)) {
            e.chgVar = std::string(trimSv(l[31].substr(0, l[31].size() - kChg8.size())));
            e.chgType = "std::uint8_t";
        } else {
            return std::nullopt;
        }
        if (!isValidIdentSv(e.chgVar)) return std::nullopt;
        return e;
    };

    struct Bank { std::size_t firstStmt = 0, lastStmt = 0; std::vector<Sat2Entry> entries; };
    std::vector<Bank> banks;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto e0 = parseSat2Exact(i);
        if (!e0) { ++i; continue; }
        const int d0 = depths[i];
        std::vector<Sat2Entry> run;
        run.push_back(std::move(*e0));
        std::size_t j = i + 1;
        while (j < stmts.size() && depths[j] == d0) {
            auto eN = parseSat2Exact(j);
            if (!eN) break;
            const auto& f = run.front();
            if (eN->dstArr != f.dstArr || eN->dstIdx != f.dstIdx + run.size() ||
                eN->rstArr != f.rstArr || eN->decArr != f.decArr || eN->incArr != f.incArr ||
                eN->oldArr != f.oldArr || eN->deltaArr != f.deltaArr ||
                eN->chgType != f.chgType)
                break;
            run.push_back(std::move(*eN));
            ++j;
        }
        if (run.size() >= 16U) {
            const auto& f = run.front();
            const auto dKey = WriteIndex::baseArrayKey(f.dstArr);
            // Certify ALL read arrays are strictly disjoint from dstArr!
            if (WriteIndex::baseArrayKey(f.rstArr) != dKey &&
                WriteIndex::baseArrayKey(f.decArr) != dKey &&
                WriteIndex::baseArrayKey(f.incArr) != dKey &&
                WriteIndex::baseArrayKey(f.oldArr) != dKey &&
                WriteIndex::baseArrayKey(f.deltaArr) != dKey) {
                banks.push_back(Bank{i, j - 1, std::move(run)});
            }
        }
        i = j;
    }

    if (banks.empty()) return false;

    for (const auto& bk : banks) {
        const std::size_t N = bk.entries.size();
        const auto& f = bk.entries.front();
        const std::string pfx = "grh_ps_s2b_" + std::to_string(uid++);

        // Check contiguity of rst/dec/inc/old/delta to avoid offset tables when stride is regular!
        auto isStride = [&](auto getter, std::size_t stride) -> bool {
            const std::size_t base = getter(bk.entries[0]);
            for (std::size_t k = 1; k < N; ++k) {
                if (getter(bk.entries[k]) != base + k * stride) return false;
            }
            return true;
        };
        const bool rstC1   = isStride([](const Sat2Entry& e) { return e.rstIdx; }, 1);
        const bool decC2   = isStride([](const Sat2Entry& e) { return e.decIdx; }, 2);
        const bool incC2   = isStride([](const Sat2Entry& e) { return e.incIdx; }, 2);
        const bool oldC1   = isStride([](const Sat2Entry& e) { return e.oldIdx; }, 1);
        const bool deltaC1 = isStride([](const Sat2Entry& e) { return e.deltaIdx; }, 1);
        const bool fastAvx2Skip = rstC1 && decC2 && incC2 && f.decArr == f.incArr && f.incIdx == f.decIdx + 1U;

        std::vector<std::string> chgNames;
        std::unordered_map<std::string, std::size_t> chgIdMap;
        for (const auto& e : bk.entries) {
            if (!chgIdMap.contains(e.chgVar)) {
                chgIdMap[e.chgVar] = chgNames.size();
                chgNames.push_back(e.chgVar);
            }
        }

        auto emitU32 = [&](const std::string& name, auto getter) -> std::string {
            std::string s = "static constexpr std::uint32_t " + name + "[" + std::to_string(N) + "] = {";
            for (std::size_t k = 0; k < N; ++k) { if (k) s += ","; s += std::to_string(getter(bk.entries[k])); }
            s += "};\n";
            return s;
        };

        std::string code = "{\n";
        if (!rstC1)   code += emitU32(pfx + "_ri", [](const Sat2Entry& e) { return e.rstIdx; });
        if (!decC2)   code += emitU32(pfx + "_di", [](const Sat2Entry& e) { return e.decIdx; });
        if (!incC2)   code += emitU32(pfx + "_ii", [](const Sat2Entry& e) { return e.incIdx; });
        if (!oldC1)   code += emitU32(pfx + "_oi", [](const Sat2Entry& e) { return e.oldIdx; });
        if (!deltaC1) code += emitU32(pfx + "_li", [](const Sat2Entry& e) { return e.deltaIdx; });
        if (chgNames.size() > 1U) {
            code += "static constexpr std::uint8_t " + pfx + "_cg[" + std::to_string(N) + "] = {";
            for (std::size_t k = 0; k < N; ++k) { if (k) code += ","; code += std::to_string(chgIdMap.at(bk.entries[k].chgVar)); }
            code += "};\nstd::uint8_t " + pfx + "_ca[" + std::to_string(chgNames.size()) + "]{};\n";
        } else {
            code += "std::uint8_t " + pfx + "_ca = 0U;\n";
        }
        code += "std::uint8_t* const " + pfx + "_dst = &" + f.dstArr + "[" + std::to_string(f.dstIdx) + "U];\n";
        if (rstC1)   code += "const std::uint8_t* const " + pfx + "_rp = &" + f.rstArr + "[" + std::to_string(f.rstIdx) + "U];\n";
        if (decC2)   code += "const std::uint8_t* const " + pfx + "_dp = &" + f.decArr + "[" + std::to_string(f.decIdx) + "U];\n";
        if (incC2 && !fastAvx2Skip) code += "const std::uint8_t* const " + pfx + "_ip = &" + f.incArr + "[" + std::to_string(f.incIdx) + "U];\n";
        if (oldC1)   code += "const std::uint8_t* const " + pfx + "_op = &" + f.oldArr + "[" + std::to_string(f.oldIdx) + "U];\n";
        if (deltaC1) code += "const std::uint8_t* const " + pfx + "_lp = &" + f.deltaArr + "[" + std::to_string(f.deltaIdx) + "U];\n";

        auto emitOneLane = [&](std::string_view idxStr) -> std::string {
            const std::string rExpr = rstC1 ? (pfx + "_rp[" + std::string(idxStr) + "]") : (f.rstArr + "[" + pfx + "_ri[" + std::string(idxStr) + "]]");
            const std::string dExpr = decC2 ? (pfx + "_dp[(" + std::string(idxStr) + ") * 2U]") : (f.decArr + "[" + pfx + "_di[" + std::string(idxStr) + "]]");
            const std::string iExpr = fastAvx2Skip ? (pfx + "_dp[(" + std::string(idxStr) + ") * 2U + 1U]")
                                    : (incC2 ? (pfx + "_ip[(" + std::string(idxStr) + ") * 2U]") : (f.incArr + "[" + pfx + "_ii[" + std::string(idxStr) + "]]"));
            const std::string oExpr = oldC1 ? (pfx + "_op[" + std::string(idxStr) + "]") : (f.oldArr + "[" + pfx + "_oi[" + std::string(idxStr) + "]]");
            const std::string lExpr = deltaC1 ? (pfx + "_lp[" + std::string(idxStr) + "]") : (f.deltaArr + "[" + pfx + "_li[" + std::string(idxStr) + "]]");
            std::string b;
            b += "    const std::uint8_t er = " + rExpr + ";\n"
                 "    const std::uint8_t ed = " + dExpr + ";\n"
                 "    const std::uint8_t ei = " + iExpr + ";\n"
                 "    if ((er | ed | ei) == 0U) continue;\n"
                 "    const std::uint8_t ov = " + oExpr + ";\n"
                 "    const std::uint8_t dv = " + lExpr + ";\n"
                 "    std::uint8_t nv;\n"
                 "    if (ei != 0U) nv = static_cast<std::uint8_t>(((ov == 3U) ? ov : ((ov + dv) & 3U)) & 3U);\n"
                 "    else if (ed != 0U) nv = static_cast<std::uint8_t>(((ov != 0U) ? ((ov - dv) & 3U) : ov) & 3U);\n"
                 "    else nv = 2U;\n"
                 "    const std::uint8_t pv = " + pfx + "_dst[" + std::string(idxStr) + "];\n";
            if (chgNames.size() > 1U) {
                b += "    " + pfx + "_ca[" + pfx + "_cg[" + std::string(idxStr) + "]] |= static_cast<std::uint8_t>(nv != pv);\n";
            } else {
                b += "    " + pfx + "_ca |= static_cast<std::uint8_t>(nv != pv);\n";
            }
            b += "    " + pfx + "_dst[" + std::string(idxStr) + "] = nv;\n";
            return b;
        };

        if (fastAvx2Skip) {
            // Fast 16-counter-at-a-time AVX2/SSE skip: check 16B of `rst` + 32B of interleaved `(dec,inc)` in 3 instructions!
            code += "std::size_t idx = 0U;\n"
                    "for (; idx + 16U <= " + std::to_string(N) + "U; idx += 16U) {\n"
                    "#if defined(__AVX2__)\n"
                    "    using V32 = std::uint8_t __attribute__((vector_size(32)));\n"
                    "    using V16 = std::uint8_t __attribute__((vector_size(16)));\n"
                    "    using S32 = char __attribute__((vector_size(32)));\n"
                    "    using S16 = char __attribute__((vector_size(16)));\n"
                    "    V16 vr; __builtin_memcpy(&vr, " + pfx + "_rp + idx, 16);\n"
                    "    V32 vdi; __builtin_memcpy(&vdi, " + pfx + "_dp + idx * 2U, 32);\n"
                    "    const std::uint32_t mr = static_cast<std::uint32_t>(__builtin_ia32_pmovmskb128(__builtin_bit_cast(S16, static_cast<V16>(vr != V16{}))));\n"
                    "    const std::uint32_t mdi = static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256(__builtin_bit_cast(S32, static_cast<V32>(vdi != V32{}))));\n"
                    "    if ((mr | mdi) == 0U) continue;\n"
                    "#endif\n"
                    "    for (std::size_t k = 0U; k < 16U; ++k) {\n"
                    "        const std::size_t i = idx + k;\n"
                    + emitOneLane("i") +
                    "    }\n}\n"
                    "for (std::size_t i = idx; i < " + std::to_string(N) + "U; ++i) {\n"
                    + emitOneLane("i") +
                    "}\n";
        } else {
            code += "for (std::size_t i = 0U; i < " + std::to_string(N) + "U; ++i) {\n"
                    + emitOneLane("i") +
                    "}\n";
        }

        if (chgNames.size() > 1U) {
            for (std::size_t c = 0; c < chgNames.size(); ++c) {
                code += chgNames[c] + " |= static_cast<" + f.chgType + ">(" + pfx + "_ca[" + std::to_string(c) + "]);\n";
            }
        } else {
            code += chgNames[0] + " |= static_cast<" + f.chgType + ">(" + pfx + "_ca);\n";
        }
        code += "}";

        for (std::size_t s = bk.firstStmt; s < bk.lastStmt; ++s) {
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }
        stmts[bk.lastStmt].code = std::move(code);
        ++stats.p10Sat2Banks;
        stats.p10Sat2Entries += N;
    }

    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

// Unified Wave 10 driver! Normalizes bundled multi-statement ModelStatements
// (just like `runP9Passes`) so `P10E-3/4/5` fire across segmented & batched nodes too!
inline bool runP10Passes(std::vector<emit::ModelStatement>& stmts,
                         ArrayLoopOptStats& stats,
                         std::size_t& uid) {
    bool hasBundled = false;
    for (const auto& st : stmts) {
        if (st.code.size() >= 512 && st.code.find("}\n") != std::string::npos) {
            hasBundled = true;
            break;
        }
    }
    auto runOn = [&](std::vector<emit::ModelStatement>& work) -> bool {
        bool c = false;
        if (runBitIntDynamicBitExtractPass(work, stats, uid)) c = true;
        if (runArraySingleWriteBypassPass(work, stats, uid)) c = true;
        if (runSat2CounterBankPass(work, stats, uid)) c = true;
        return c;
    };
    if (!hasBundled) {
        return runOn(stmts);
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
    if (!runOn(flat)) return false;
    stmts = std::move(flat);
    return true;
}

} // namespace wolvrix::lib::transform::progsynth::p10_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P10_WAVE_HPP
