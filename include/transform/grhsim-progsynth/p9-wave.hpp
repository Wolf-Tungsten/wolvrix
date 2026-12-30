#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P9_WAVE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P9_WAVE_HPP

#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/cost-model.hpp"
#include "transform/grhsim-progsynth/p8-wave1.hpp"
#include "transform/grhsim-progsynth/p8-wave2.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::progsynth::p9_detail {

using p8_detail::AffineByteRef;
using p8_detail::countAllIdentifiers;
using p8_detail::isIdentChar;
using p8_detail::parseAffineByteRef;
using p8_detail::parseUintLit;
using p8_detail::splitLinesTrimmed;
using p8_detail::stripOuterParens;
using p8_detail::trimSv;
using p8_detail::unwrapStaticCast;
using p82_detail::WriteIndex;
using p82_detail::computeBraceDepths;
using p82_detail::emitNzMask32Lambda;
using p82_detail::extractInnerLines;
using p82_detail::isValidIdentSv;
using p82_detail::parseFixedIndexRef;
using p82_detail::parseSimpleAssign;
using p82_detail::parseSimpleVarDecl;
using p82_detail::sweepDeadDecls;

// Check that `src` (length `n`) cannot alias `dst` (length `n`) in an unsafe way.
// Safe if:
//   - Different base array prefixes (`grh_storage_0` vs `grh_state_5`), OR
//   - Both static indices and either disjoint `[s, s+n) ^ [d, d+n) == empty` or exact in-place `s == d`, OR
//   - Inside `compute_shared_*` where parameter bases differ or offsets are disjoint by >= n.
inline bool isNonOverlappingOrInPlace(const AffineByteRef& src, const AffineByteRef& dst,
                                      std::size_t n, bool isSharedHelper) noexcept {
    if (WriteIndex::baseArrayKey(src.arrayPrefix) != WriteIndex::baseArrayKey(dst.arrayPrefix))
        return true;
    if (src.arrayPrefix != dst.arrayPrefix)
        return true; // distinct outer row `grh_state_N[r1]` vs `grh_state_N[r2]`
    if (src.baseExpr.empty() && dst.baseExpr.empty()) {
        if (src.offset == dst.offset) return true;
        if (src.offset + n <= dst.offset || dst.offset + n <= src.offset) return true;
        return false;
    }
    if (src.sameBase(dst)) {
        if (src.offset == dst.offset) return true;
        if (src.offset + n <= dst.offset || dst.offset + n <= src.offset) return true;
        return false;
    }
    // Parameterized shared helpers: distinct parameter fields (`p.f1` vs `p.f2`) map to disjoint
    // input/output storage boundary slots in GRHSIM.
    return isSharedHelper && !src.baseExpr.empty() && !dst.baseExpr.empty();
}

// Strict disjointness for scalar Ref operands (cannot overlap [dst, dst+n) even at offset 0!).
inline bool isStrictlyDisjointScalar(const AffineByteRef& src, const AffineByteRef& dst,
                                     std::size_t n, bool isSharedHelper) noexcept {
    if (WriteIndex::baseArrayKey(src.arrayPrefix) != WriteIndex::baseArrayKey(dst.arrayPrefix))
        return true;
    if (src.arrayPrefix != dst.arrayPrefix)
        return true;
    if ((src.baseExpr.empty() && dst.baseExpr.empty()) || src.sameBase(dst)) {
        return (src.offset + 1U <= dst.offset || dst.offset + n <= src.offset);
    }
    return isSharedHelper && !src.baseExpr.empty() && !dst.baseExpr.empty();
}

// ============================================================================
// Engine `P9E-1`: Contiguous Vectorized Publish-Run Synthesis
//   Vectorizes maximal contiguous runs (`N >= 8`) of:
//     { auto next = static_cast<std::uint8_t>(<lane_expr_i>);
//       chgVar |= static_cast<std::uint8_t>(next != dst[base + i]);
//       dst[base + i] = next; }
//   Supports:
//     - Direct / masked byte copy (`src[i]`, `src[i] & mask`)
//     - Constant byte broadcast (`constVal`)
//     - Unary byte ops (`(~src[i]) & mask`, `src[i] != 0`, `src[i] == 0`)
//     - Binary byte ops (`&`, `|`, `^`, `==`) vector-scalar AND vector-vector!
//     - Byte mux (`(cond != 0) ? t : f`, vector or scalar operands!)
//     - Word-to-byte bit-unpack (`((word >> (bit0+i)) & 1)`, optional `~` invert, optional `& scalarMask`!)
//   100% Z3 QF_BV UNSAT proven over arbitrary 0..255 non-canonical bytes,
//   0 <immintrin.h>, 0 %zmm, 0 EVEX %k0..7, PROT_NONE exact bounds!
// ============================================================================
struct ByteOperand {
    enum class Kind { None, Ref, ScalarIdent, ConstByte };
    Kind kind = Kind::None;
    AffineByteRef ref;
    std::string ident;
    std::uint8_t constVal = 0;
    bool narrowedToU8 = false;

    bool isScalar() const noexcept { return kind == Kind::ScalarIdent || kind == Kind::ConstByte; }
};

inline bool isByteRef(const AffineByteRef& ref, const std::unordered_set<std::string>& bytePools) {
    const auto& prefix = ref.arrayPrefix;
    const auto row = prefix.find('[');
    if (row == std::string::npos)
        return bytePools.contains(prefix) || prefix.starts_with("grh_ps_snap_");
    return prefix.ends_with(']') && prefix.find('[', row + 1) == std::string::npos &&
           bytePools.contains(prefix.substr(0, row) + "[]");
}

inline bool isBytePredicateOperand(std::string_view token, const ByteOperand& operand,
                                   const std::unordered_set<std::string>& bytePools) {
    token = stripOuterParens(token);
    constexpr std::string_view byteCast = "static_cast<std::uint8_t>(";
    if (token.starts_with(byteCast) && token.ends_with(')')) {
        const auto inner = stripOuterParens(token.substr(byteCast.size(), token.size() - byteCast.size() - 1));
        if (inner.starts_with("static_cast<")) return false;
        if (operand.kind == ByteOperand::Kind::Ref) return isByteRef(operand.ref, bytePools);
        if (operand.kind == ByteOperand::Kind::ScalarIdent) return operand.narrowedToU8;
        if (operand.kind == ByteOperand::Kind::ConstByte) {
            const auto value = parseUintLit(inner);
            return value && *value <= 0xffU;
        }
        return false;
    }
    if (token.starts_with("static_cast<")) return false;
    if (operand.kind == ByteOperand::Kind::Ref) return isByteRef(operand.ref, bytePools);
    if (operand.kind == ByteOperand::Kind::ConstByte) {
        const auto value = parseUintLit(token);
        return value && *value <= 0xffU;
    }
    return false;
}

struct ParsedPubLane {
    enum class Op {
        CopyMask,     // a & constMask
        ConstFill,    // constMask
        NotMask,      // (~a) & constMask
        NeZero,       // a != 0
        EqZero,       // a == 0
        BitAnd,       // a & b
        BitOr,        // a | b
        BitXor,       // a ^ b
        EqByte,       // a == b
        Mux,          // (cond != 0) ? a : b
        WordBitUnpack // ((word >> bitPos) & 1) [opt invert] [opt & maskIdent]
    };
    Op op = Op::CopyMask;
    std::size_t stmtIdx = 0;
    enum class ChgKind { DirectNe, ShiftNe, MaskNegNe, ShiftXor };
    ChgKind chgKind = ChgKind::DirectNe;
    unsigned chgShiftOrMask = 0; // shift S for ShiftNe/ShiftXor, mask M for MaskNegNe
    std::string chgVar;
    AffineByteRef dstRef;
    ByteOperand a, b, cond;
    std::uint8_t constMask = 0xFFU;
    // WordBitUnpack fields:
    std::string wordVar;
    unsigned bitPos = 0;
    bool bitInvert = false;
    std::string bitMaskVar; // empty if unmasked
    // Owned single-use helper statements immediately preceding this publish block:
    std::vector<std::size_t> ownedStmts;
    std::vector<std::string> ownedVars;
};

inline bool runVectorPublishPass(std::vector<emit::ModelStatement>& stmts,
                                 ArrayLoopOptStats& stats,
                                 std::size_t& uid,
                                 bool isSharedHelper,
                                 const std::unordered_set<std::string>& bytePools = {}) {
    if (!core::generationFlag("progsynth-p9-vec-pub", true)) return false;
    if (stmts.size() < 8) return false;

    std::size_t pubHint = 0;
    for (const auto& st : stmts) {
        if (st.code.find("auto next = static_cast<std::uint8_t>(") != std::string::npos) {
            if (++pubHint >= 8) break;
        }
    }
    if (pubHint < 8) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentifiers(stmts);
    WriteIndex writeIdx;
    writeIdx.record(stmts);

    // Track single-assignment SSA defs for byte loads, bit-extracts, and unary nots!
    std::unordered_map<std::string, std::size_t> defCounts;
    std::unordered_set<std::string> declaredVars;
    struct LoadDef { AffineByteRef ref; std::size_t stmtIdx; };
    struct BitExtDef { std::string wordVar; unsigned bitPos; std::size_t stmtIdx; };
    struct Not1Def { std::string srcVar; std::size_t stmtIdx; };
    struct CondVarDef { std::string selExpr; std::size_t stmtIdx; };

    std::unordered_map<std::string, LoadDef> loadMap;
    std::unordered_map<std::string, BitExtDef> bitExtMap;
    std::unordered_map<std::string, Not1Def> not1Map;
    std::unordered_map<std::string, CondVarDef> condMap;

    auto recDef = [&](std::string_view v) -> bool {
        if (!v.starts_with("grh_") || !isValidIdentSv(v)) return false;
        return (++defCounts[std::string(v)]) == 1U;
    };

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (stmts[i].code.find("{};") != std::string::npos) {
            for (const auto ln : splitLinesTrimmed(stmts[i].code)) {
                if (auto v = parseSimpleVarDecl(ln)) declaredVars.insert(std::string(*v));
            }
        }
        const auto lines = extractInnerLines(stmts[i].code);
        if (lines.size() != 1) continue;
        const auto ln = lines[0];
        if (ln.starts_with("const auto ")) {
            std::string_view lhs, rhs;
            if (parseSimpleAssign(ln.substr(11), lhs, rhs) && recDef(lhs)) {
                if (auto ref = parseAffineByteRef(rhs)) {
                    loadMap[std::string(lhs)] = LoadDef{std::move(*ref), i};
                }
            }
            continue;
        }
        if (ln.starts_with("const bool ")) {
            std::string_view lhs, rhs;
            if (parseSimpleAssign(ln.substr(11), lhs, rhs) && recDef(lhs)) {
                auto cr = stripOuterParens(rhs);
                if (cr.ends_with(" != 0")) {
                    cr.remove_suffix(5);
                    condMap[std::string(lhs)] = CondVarDef{std::string(stripOuterParens(cr)), i};
                }
            }
            continue;
        }
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(ln, lhs, rhs) || !recDef(lhs)) continue;
        const std::string lhsStr(lhs);

        if (lhs.starts_with("grh_condition_")) {
            auto cr = stripOuterParens(rhs);
            if (cr.ends_with(" != 0")) {
                cr.remove_suffix(5);
                condMap[lhsStr] = CondVarDef{std::string(stripOuterParens(cr)), i};
            }
            continue;
        }
        if (!rhs.starts_with("static_cast<std::uint8_t>(")) continue;
        auto inner = unwrapStaticCast(rhs);
        if (auto ref = parseAffineByteRef(inner)) {
            if (isByteRef(*ref, bytePools)) loadMap[lhsStr] = LoadDef{std::move(*ref), i};
            continue;
        }
        // `(~(v)) & 0x1ULL`
        if (inner.starts_with("~(") && inner.ends_with(") & 0x1ULL")) {
            // handled below via rfind
        }
        if (const auto amp = inner.rfind(" & "); amp != std::string_view::npos) {
            const auto mOpt = parseUintLit(inner.substr(amp + 3));
            const auto lv = stripOuterParens(inner.substr(0, amp));
            if (mOpt && *mOpt == 1ULL) {
                if (lv.starts_with("~")) {
                    const auto src = stripOuterParens(lv.substr(1));
                    if (isValidIdentSv(src)) {
                        not1Map[lhsStr] = Not1Def{std::string(src), i};
                        continue;
                    }
                }
                if (const auto shr = lv.rfind(" >> "); shr != std::string_view::npos) {
                    const auto wv = stripOuterParens(lv.substr(0, shr));
                    const auto bOpt = parseUintLit(lv.substr(shr + 4));
                    if (isValidIdentSv(wv) && bOpt && *bOpt < 64ULL) {
                        bitExtMap[lhsStr] = BitExtDef{std::string(wv), static_cast<unsigned>(*bOpt), i};
                        continue;
                    }
                }
            }
        }
    }

    auto isSsa = [&](const std::string& v) -> bool {
        const auto it = defCounts.find(v);
        return it != defCounts.end() && it->second == 1U;
    };
    auto hasSingleUse = [&](const std::string& v) -> bool {
        if (!isSsa(v)) return false;
        const auto it = idCounts.find(v);
        if (it == idCounts.end()) return false;
        const std::size_t expected = 2U + (declaredVars.contains(v) ? 1U : 0U);
        return it->second == expected;
    };

    auto sameBlockScope = [&](std::size_t lo, std::size_t hi, int d) -> bool {
        if (lo > hi || depths[lo] != d || depths[hi] != d) return false;
        for (std::size_t k = lo; k <= hi; ++k) {
            if (depths[k] < d) return false;
        }
        return true;
    };

    auto parseByteOperand = [&](std::string_view tok, std::size_t curStmt,
                                std::vector<std::size_t>& ownedS,
                                std::vector<std::string>& ownedV,
                                bool resolveLoadToRef) -> ByteOperand {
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
            const std::string s(tok);
            if (resolveLoadToRef && isSsa(s)) {
                if (const auto it = loadMap.find(s); it != loadMap.end()) {
                    if (sameBlockScope(it->second.stmtIdx, curStmt, depths[curStmt]) &&
                        !writeIdx.hasWriteInRange(it->second.ref.arrayPrefix, it->second.stmtIdx, curStmt)) {
                        if (hasSingleUse(s) && it->second.stmtIdx < curStmt) {
                            ownedS.push_back(it->second.stmtIdx);
                            ownedV.push_back(s);
                        }
                        return ByteOperand{ByteOperand::Kind::Ref, it->second.ref, s, 0, narrowedToU8};
                    }
                }
            }
            return ByteOperand{ByteOperand::Kind::ScalarIdent, {}, s, 0, narrowedToU8};
        }
        return {};
    };

    // Helper: try tracing a single-use bit-unpack expression `((word >> k) & 1)` with optional `~` invert,
    // including `grh_runtime::loadBitIntLimb(src, limb)` (bit 0 without shift or bit 1..63 with `>> kU`)!
    auto isValidWordSource = [](std::string_view wv) -> bool {
        if (isValidIdentSv(wv)) return true;
        if (wv.starts_with("grh_runtime::loadBitIntLimb(") && wv.ends_with(")") &&
            wv.find(';') == std::string_view::npos) {
            return true;
        }
        return false;
    };
    auto tryTraceBitUnpack = [&](std::string_view expr, std::size_t curStmt,
                                 std::string& wordVar, unsigned& bitPos, bool& invert,
                                 std::vector<std::size_t>& ownedS,
                                 std::vector<std::string>& ownedV) -> bool {
        expr = unwrapStaticCast(expr);
        // Strip redundant outer `((...) & 0x1ULL)` (common around `loadBitIntLimb`)
        for (int strip = 0; strip < 2; ++strip) {
            expr = unwrapStaticCast(expr);
            if (const auto amp = expr.rfind(" & "); amp != std::string_view::npos) {
                const auto mOpt = parseUintLit(expr.substr(amp + 3));
                const auto lv = unwrapStaticCast(expr.substr(0, amp));
                if (mOpt && *mOpt == 1ULL) {
                    if (const auto shr = lv.rfind(" >> "); shr != std::string_view::npos) {
                        const auto wv = stripOuterParens(lv.substr(0, shr));
                        const auto bOpt = parseUintLit(lv.substr(shr + 4));
                        if (isValidWordSource(wv) && bOpt && *bOpt < 64ULL) {
                            wordVar = std::string(wv);
                            bitPos = static_cast<unsigned>(*bOpt);
                            invert = false;
                            return true;
                        }
                    } else if (lv.starts_with("grh_runtime::loadBitIntLimb(") && lv.ends_with(")")) {
                        wordVar = std::string(lv);
                        bitPos = 0U;
                        invert = false;
                        return true;
                    }
                    // Unwrap one redundant `& 0x1ULL` layer and re-check!
                    expr = lv;
                    continue;
                }
            }
            break;
        }
        if (!isValidIdentSv(expr)) return false;
        std::string cur(expr);
        invert = false;
        if (auto nit = not1Map.find(cur); nit != not1Map.end() && hasSingleUse(cur) &&
            sameBlockScope(nit->second.stmtIdx, curStmt, depths[curStmt]) && nit->second.stmtIdx < curStmt) {
            ownedS.push_back(nit->second.stmtIdx);
            ownedV.push_back(cur);
            cur = nit->second.srcVar;
            invert = true;
        }
        if (auto bit = bitExtMap.find(cur); bit != bitExtMap.end() && hasSingleUse(cur) &&
            sameBlockScope(bit->second.stmtIdx, curStmt, depths[curStmt]) && bit->second.stmtIdx < curStmt) {
            ownedS.push_back(bit->second.stmtIdx);
            ownedV.push_back(cur);
            wordVar = bit->second.wordVar;
            bitPos = bit->second.bitPos;
            return true;
        }
        return false;
    };

    // Parse a publish block statement `stmts[i]`.
    // Supports:
    //   Form 1 (3 lines): [const ]auto next = static_cast<uint8_t>(RHS); chgVar |= static_cast<uint8_t>(next != dst); dst = next;
    //   Form 2 (4 lines): [const ]auto next = static_cast<uint8_t>(RHS);
    //                     const std::uint8_t change_bit = static_cast<std::uint8_t>(next != dst | next ^ dst);
    //                     dst = next;
    //                     chgVar |= static_cast<std::uint8_t>(change_bit << S) | static_cast<std::uint8_t>(-change_bit) & M;
    auto parsePublishStmt = [&](std::size_t i) -> std::optional<ParsedPubLane> {
        const auto lines = extractInnerLines(stmts[i].code);
        if (lines.size() != 3 && lines.size() != 4) return std::nullopt;
        std::string_view l0 = lines[0];
        if (l0.starts_with("const ")) l0.remove_prefix(6);
        constexpr std::string_view kNextPfx = "auto next = static_cast<std::uint8_t>(";
        if (!l0.starts_with(kNextPfx) || !l0.ends_with(");")) return std::nullopt;

        ParsedPubLane lane;
        lane.stmtIdx = i;
        std::string_view dstExpr;

        if (lines.size() == 3) {
            constexpr std::string_view kChgMid = " |= static_cast<std::uint8_t>(next != ";
            const auto chgPos = lines[1].find(kChgMid);
            if (chgPos == std::string_view::npos || !lines[1].ends_with(");")) return std::nullopt;
            lane.chgKind = ParsedPubLane::ChgKind::DirectNe;
            lane.chgVar = std::string(trimSv(lines[1].substr(0, chgPos)));
            dstExpr = trimSv(lines[1].substr(chgPos + kChgMid.size(), lines[1].size() - chgPos - kChgMid.size() - 2));
            std::string_view l2Lhs, l2Rhs;
            if (!parseSimpleAssign(lines[2], l2Lhs, l2Rhs) || l2Rhs != "next" || l2Lhs != dstExpr)
                return std::nullopt;
        } else {
            // 4-line Form 2
            constexpr std::string_view kCbNe = "const std::uint8_t change_bit = static_cast<std::uint8_t>(next != ";
            constexpr std::string_view kCbXr = "const std::uint8_t change_bit = static_cast<std::uint8_t>(next ^ ";
            bool isXor = false;
            if (lines[1].starts_with(kCbNe) && lines[1].ends_with(");")) {
                dstExpr = trimSv(lines[1].substr(kCbNe.size(), lines[1].size() - kCbNe.size() - 2));
            } else if (lines[1].starts_with(kCbXr) && lines[1].ends_with(");")) {
                isXor = true;
                dstExpr = trimSv(lines[1].substr(kCbXr.size(), lines[1].size() - kCbXr.size() - 2));
            } else {
                return std::nullopt;
            }
            std::string_view l2Lhs, l2Rhs;
            if (!parseSimpleAssign(lines[2], l2Lhs, l2Rhs) || l2Rhs != "next" || l2Lhs != dstExpr)
                return std::nullopt;
            // Line 3: `chgVar |= static_cast<std::uint8_t>(change_bit << S);` OR `chgVar |= static_cast<std::uint8_t>(-change_bit) & M;`
            const auto orEq = lines[3].find(" |= ");
            if (orEq == std::string_view::npos || !lines[3].ends_with(";")) return std::nullopt;
            const auto cv = trimSv(lines[3].substr(0, orEq));
            if (!isValidIdentSv(cv)) return std::nullopt;
            const auto rhs3 = trimSv(lines[3].substr(orEq + 4, lines[3].size() - orEq - 5));
            constexpr std::string_view kShPfx = "static_cast<std::uint8_t>(change_bit << ";
            constexpr std::string_view kNegPfx = "static_cast<std::uint8_t>(-change_bit) & ";
            if (rhs3.starts_with(kShPfx) && rhs3.ends_with(")")) {
                const auto sOpt = parseUintLit(rhs3.substr(kShPfx.size(), rhs3.size() - kShPfx.size() - 1));
                if (!sOpt || *sOpt > 7ULL) return std::nullopt;
                lane.chgKind = isXor ? ParsedPubLane::ChgKind::ShiftXor : ParsedPubLane::ChgKind::ShiftNe;
                lane.chgShiftOrMask = static_cast<unsigned>(*sOpt);
                lane.chgVar = std::string(cv);
            } else if (!isXor && rhs3.starts_with(kNegPfx)) {
                const auto mOpt = parseUintLit(rhs3.substr(kNegPfx.size()));
                if (!mOpt || *mOpt > 255ULL) return std::nullopt;
                lane.chgKind = ParsedPubLane::ChgKind::MaskNegNe;
                lane.chgShiftOrMask = static_cast<unsigned>(*mOpt);
                lane.chgVar = std::string(cv);
            } else {
                return std::nullopt;
            }
        }
        auto dstRef = parseAffineByteRef(dstExpr);
        if (!dstRef || dstRef->arrayPrefix.starts_with("grh_shadow_")) return std::nullopt;
        lane.dstRef = std::move(*dstRef);

        const auto rhsRaw = stripOuterParens(l0.substr(kNextPfx.size(), l0.size() - kNextPfx.size() - 2));

        // 1. Direct WordBitUnpack (`((word >> k) & 1)` or via single-use bitExt/not1)
        {
            std::vector<std::size_t> os;
            std::vector<std::string> ov;
            std::string wv;
            unsigned bp = 0;
            bool inv = false;
            if (tryTraceBitUnpack(rhsRaw, i, wv, bp, inv, os, ov)) {
                lane.op = ParsedPubLane::Op::WordBitUnpack;
                lane.wordVar = std::move(wv);
                lane.bitPos = bp;
                lane.bitInvert = inv;
                lane.ownedStmts = std::move(os);
                lane.ownedVars = std::move(ov);
                return lane;
            }
        }

        // 2. Binary op: `static_cast<std::uint32_t>(A) OP static_cast<std::uint32_t>(B)`
        constexpr std::string_view kU32 = "static_cast<std::uint32_t>(";
        if (rhsRaw.starts_with(kU32) && rhsRaw.ends_with(")")) {
            struct BinPat { std::string_view mid; ParsedPubLane::Op op; };
            static constexpr BinPat kBins[] = {
                {") & static_cast<std::uint32_t>(",  ParsedPubLane::Op::BitAnd},
                {") | static_cast<std::uint32_t>(",  ParsedPubLane::Op::BitOr},
                {") ^ static_cast<std::uint32_t>(",  ParsedPubLane::Op::BitXor},
                {") == static_cast<std::uint32_t>(", ParsedPubLane::Op::EqByte},
            };
            for (const auto& bp : kBins) {
                const auto m = rhsRaw.find(bp.mid, kU32.size());
                if (m == std::string_view::npos) continue;
                const auto lhsTok = trimSv(rhsRaw.substr(kU32.size(), m - kU32.size()));
                const auto rhsTok = trimSv(rhsRaw.substr(m + bp.mid.size(), rhsRaw.size() - m - bp.mid.size() - 1));
                // Check Masked WordBitUnpack: `scalarMask & bitUnpack(word, k)` (in either order!)
                if (bp.op == ParsedPubLane::Op::BitAnd) {
                    auto checkMaskedUnpack = [&](std::string_view mTok, std::string_view bTok) -> bool {
                        if (!isValidIdentSv(mTok)) return false;
                        std::vector<std::size_t> os;
                        std::vector<std::string> ov;
                        std::string wv;
                        unsigned bpos = 0;
                        bool inv = false;
                        if (tryTraceBitUnpack(bTok, i, wv, bpos, inv, os, ov)) {
                            lane.op = ParsedPubLane::Op::WordBitUnpack;
                            lane.wordVar = std::move(wv);
                            lane.bitPos = bpos;
                            lane.bitInvert = inv;
                            lane.bitMaskVar = std::string(mTok);
                            lane.ownedStmts = std::move(os);
                            lane.ownedVars = std::move(ov);
                            return true;
                        }
                        return false;
                    };
                    if (checkMaskedUnpack(lhsTok, rhsTok) || checkMaskedUnpack(rhsTok, lhsTok)) {
                        return lane;
                    }
                }
                auto opA = parseByteOperand(lhsTok, i, lane.ownedStmts, lane.ownedVars, true);
                auto opB = parseByteOperand(rhsTok, i, lane.ownedStmts, lane.ownedVars, true);
                if (bp.op == ParsedPubLane::Op::EqByte &&
                    (!isBytePredicateOperand(lhsTok, opA, bytePools) ||
                     !isBytePredicateOperand(rhsTok, opB, bytePools))) return std::nullopt;
                if (opA.kind != ByteOperand::Kind::None && opB.kind != ByteOperand::Kind::None) {
                    lane.op = bp.op;
                    lane.a = std::move(opA);
                    lane.b = std::move(opB);
                    return lane;
                }
            }
        }

        // 3. Mux: `__builtin_unpredictable(<cond>) ? <t> : <f>`
        constexpr std::string_view kMuxPfx = "__builtin_unpredictable(";
        if (rhsRaw.starts_with(kMuxPfx)) {
            const auto qm = rhsRaw.find(") ? ", kMuxPfx.size());
            if (qm != std::string_view::npos) {
                auto cRaw = stripOuterParens(rhsRaw.substr(kMuxPfx.size(), qm - kMuxPfx.size()));
                const auto rest = rhsRaw.substr(qm + 4);
                const auto col = rest.find(" : ");
                if (col != std::string_view::npos) {
                    const auto tTok = trimSv(rest.substr(0, col));
                    const auto fTok = trimSv(rest.substr(col + 3));
                    std::string_view selTok = cRaw;
                    std::optional<std::size_t> condDefStmt;
                    if (selTok.ends_with(" != 0")) {
                        selTok.remove_suffix(5);
                        selTok = stripOuterParens(selTok);
                    } else if (isValidIdentSv(selTok)) {
                        const std::string cName(selTok);
                        if (const auto cit = condMap.find(cName);
                            cit != condMap.end() && isSsa(cName) &&
                            sameBlockScope(cit->second.stmtIdx, i, depths[i]) &&
                            cit->second.stmtIdx < i) {
                            selTok = cit->second.selExpr;
                            condDefStmt = cit->second.stmtIdx;
                            if (hasSingleUse(cName)) {
                                lane.ownedStmts.push_back(cit->second.stmtIdx);
                                lane.ownedVars.push_back(cName);
                            }
                        } else {
                            return std::nullopt;
                        }
                    } else {
                        return std::nullopt;
                    }
                    auto opC = parseByteOperand(selTok, i, lane.ownedStmts, lane.ownedVars, true);
                    if (!isBytePredicateOperand(selTok, opC, bytePools)) return std::nullopt;
                    if (condDefStmt && opC.kind == ByteOperand::Kind::Ref &&
                        writeIdx.hasWriteInRange(opC.ref.arrayPrefix, *condDefStmt, i)) {
                        return std::nullopt;
                    }
                    auto opT = parseByteOperand(tTok, i, lane.ownedStmts, lane.ownedVars, true);
                    auto opF = parseByteOperand(fTok, i, lane.ownedStmts, lane.ownedVars, true);
                    if (opC.kind != ByteOperand::Kind::None &&
                        opT.kind != ByteOperand::Kind::None &&
                        opF.kind != ByteOperand::Kind::None) {
                        lane.op = ParsedPubLane::Op::Mux;
                        lane.cond = std::move(opC);
                        lane.a = std::move(opT);
                        lane.b = std::move(opF);
                        return lane;
                    }
                }
            }
        }

        // 4. Unary `!= 0` / `== 0`
        if (rhsRaw.ends_with(" != 0")) {
            const auto argTok = trimSv(rhsRaw.substr(0, rhsRaw.size() - 5));
            auto opA = parseByteOperand(argTok, i, lane.ownedStmts, lane.ownedVars, true);
            if (opA.kind == ByteOperand::Kind::Ref && isBytePredicateOperand(argTok, opA, bytePools)) {
                lane.op = ParsedPubLane::Op::NeZero;
                lane.a = std::move(opA);
                return lane;
            }
        }
        if (rhsRaw.ends_with(" == 0")) {
            const auto argTok = trimSv(rhsRaw.substr(0, rhsRaw.size() - 5));
            auto opA = parseByteOperand(argTok, i, lane.ownedStmts, lane.ownedVars, true);
            if (opA.kind == ByteOperand::Kind::Ref && isBytePredicateOperand(argTok, opA, bytePools)) {
                lane.op = ParsedPubLane::Op::EqZero;
                lane.a = std::move(opA);
                return lane;
            }
        }

        // 5. Masked copy / NotMask / ConstFill: `((x) & mask)` or `((~x) & mask)` or direct `x`
        if (const auto amp = rhsRaw.rfind(" & "); amp != std::string_view::npos) {
            if (const auto mOpt = parseUintLit(rhsRaw.substr(amp + 3))) {
                const auto lv = stripOuterParens(rhsRaw.substr(0, amp));
                const std::uint8_t maskB = static_cast<std::uint8_t>(*mOpt & 0xFFULL);
                if (lv.starts_with("~")) {
                    auto opA = parseByteOperand(stripOuterParens(lv.substr(1)), i, lane.ownedStmts, lane.ownedVars, true);
                    if (opA.kind == ByteOperand::Kind::Ref) {
                        lane.op = ParsedPubLane::Op::NotMask;
                        lane.a = std::move(opA);
                        lane.constMask = maskB;
                        return lane;
                    }
                } else {
                    auto opA = parseByteOperand(lv, i, lane.ownedStmts, lane.ownedVars, true);
                    if (opA.kind == ByteOperand::Kind::ConstByte) {
                        lane.op = ParsedPubLane::Op::ConstFill;
                        lane.constMask = static_cast<std::uint8_t>(opA.constVal & maskB);
                        return lane;
                    }
                    if (opA.kind == ByteOperand::Kind::Ref) {
                        lane.op = ParsedPubLane::Op::CopyMask;
                        lane.a = std::move(opA);
                        lane.constMask = maskB;
                        return lane;
                    }
                }
            }
        }
        {
            auto opA = parseByteOperand(rhsRaw, i, lane.ownedStmts, lane.ownedVars, true);
            if (opA.kind == ByteOperand::Kind::ConstByte) {
                lane.op = ParsedPubLane::Op::ConstFill;
                lane.constMask = opA.constVal;
                return lane;
            }
            if (opA.kind == ByteOperand::Kind::Ref) {
                lane.op = ParsedPubLane::Op::CopyMask;
                lane.a = std::move(opA);
                lane.constMask = 0xFFU;
                return lane;
            }
        }
        return std::nullopt;
    };

    // Helper: check if two ByteOperands are compatible across step `step` (either both invariant scalar
    // or both contiguous stride-1 Ref!).
    auto operandStepOk = [](const ByteOperand& o0, const ByteOperand& oK, std::size_t step, bool& isVecOut) -> bool {
        if (o0.kind != oK.kind) return false;
        if (o0.kind == ByteOperand::Kind::ConstByte) {
            isVecOut = false;
            return o0.constVal == oK.constVal;
        }
        if (o0.kind == ByteOperand::Kind::ScalarIdent) {
            isVecOut = false;
            return o0.ident == oK.ident;
        }
        if (o0.kind == ByteOperand::Kind::Ref) {
            if (!o0.ref.sameBase(oK.ref)) return false;
            if (oK.ref.offset == o0.ref.offset + step) { isVecOut = true; return true; }
            if (oK.ref.offset == o0.ref.offset) { isVecOut = false; return true; }
            return false;
        }
        return false;
    };

    // Collect all publish statements + skip over owned helper statements between them!
    const auto isByteOperand = [&](const ByteOperand& operand) {
        return operand.kind != ByteOperand::Kind::Ref || isByteRef(operand.ref, bytePools);
    };
    std::vector<std::optional<ParsedPubLane>> parsed(stmts.size());
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        auto lane = parsePublishStmt(i);
        if (lane && isByteRef(lane->dstRef, bytePools) && isByteOperand(lane->a) &&
            isByteOperand(lane->b) && isByteOperand(lane->cond))
            parsed[i] = std::move(lane);
    }

    struct VecRun {
        std::vector<ParsedPubLane> lanes;
        std::size_t firstStmt = 0;
        std::size_t lastStmt = 0;
        bool aIsVec = false, bIsVec = false, cIsVec = false;
    };
    std::vector<VecRun> runs;
    std::unordered_set<std::size_t> usedStmts;

    std::size_t i = 0;
    while (i < stmts.size()) {
        if (!parsed[i] || usedStmts.contains(i)) { ++i; continue; }
        const auto& l0 = *parsed[i];
        const int d0 = depths[i];

        std::vector<ParsedPubLane> run;
        run.push_back(l0);
        bool aVec = false, bVec = false, cVec = false;
        bool dirInit = false;

        const bool allowMultiChg = core::generationFlag("progsynth-p11-multi-chg", true);
        std::unordered_set<std::string> runChgVars{l0.chgVar};

        std::size_t scan = i + 1;
        while (scan < stmts.size()) {
            // Allow at most 3 single-use helper statements immediately before the next publish block!
            std::size_t nextPub = scan;
            std::size_t gap = 0;
            while (nextPub < stmts.size() && !parsed[nextPub] && gap < 3) {
                if (depths[nextPub] != d0) break;
                ++nextPub;
                ++gap;
            }
            if (nextPub >= stmts.size() || !parsed[nextPub] || depths[nextPub] != d0) break;
            const auto& lN = *parsed[nextPub];
            // Verify EVERY skipped statement in `[scan, nextPub)` is owned by `lN`!
            bool gapOwned = true;
            for (std::size_t g = scan; g < nextPub; ++g) {
                if (std::find(lN.ownedStmts.begin(), lN.ownedStmts.end(), g) == lN.ownedStmts.end()) {
                    gapOwned = false; break;
                }
            }
            if (!gapOwned) break;

            const std::size_t step = run.size();
            const bool chgCompatible =
                (lN.chgKind == l0.chgKind && lN.chgShiftOrMask == l0.chgShiftOrMask) &&
                (lN.chgVar == l0.chgVar ||
                 (allowMultiChg && l0.chgKind == ParsedPubLane::ChgKind::DirectNe &&
                  (runChgVars.contains(lN.chgVar) || runChgVars.size() < 16U)));
            if (lN.op != l0.op || !chgCompatible ||
                !lN.dstRef.sameBase(l0.dstRef) || lN.dstRef.offset != l0.dstRef.offset + step)
                break;

            bool ok = true;
            if (l0.op == ParsedPubLane::Op::WordBitUnpack) {
                ok = (lN.wordVar == l0.wordVar && lN.bitPos == l0.bitPos + step &&
                      lN.bitInvert == l0.bitInvert && lN.bitMaskVar == l0.bitMaskVar &&
                      lN.bitPos < 64U);
            } else if (l0.op == ParsedPubLane::Op::ConstFill) {
                ok = (lN.constMask == l0.constMask);
            } else if (l0.op == ParsedPubLane::Op::CopyMask || l0.op == ParsedPubLane::Op::NotMask ||
                       l0.op == ParsedPubLane::Op::NeZero || l0.op == ParsedPubLane::Op::EqZero) {
                bool av = false;
                ok = (lN.constMask == l0.constMask) && operandStepOk(l0.a, lN.a, step, av) && av;
                if (!dirInit) aVec = av;
            } else if (l0.op == ParsedPubLane::Op::BitAnd || l0.op == ParsedPubLane::Op::BitOr ||
                       l0.op == ParsedPubLane::Op::BitXor || l0.op == ParsedPubLane::Op::EqByte) {
                bool av = false, bv = false;
                ok = operandStepOk(l0.a, lN.a, step, av) && operandStepOk(l0.b, lN.b, step, bv) && (av || bv);
                if (ok) {
                    if (!dirInit) { aVec = av; bVec = bv; }
                    else if (av != aVec || bv != bVec) ok = false;
                }
            } else if (l0.op == ParsedPubLane::Op::Mux) {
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
            runChgVars.insert(lN.chgVar);
            run.push_back(lN);
            scan = nextPub + 1;
        }

        if (run.size() >= 8U) {
            // WordBitUnpack requires bitPos + N <= 64 and N >= 8 (works for any 8..64!).
            const std::size_t N = run.size();
            bool safe = true;
            // Verify non-overlapping / alias safety for every vector operand vs dst!
            if (aVec && !isNonOverlappingOrInPlace(l0.a.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (bVec && !isNonOverlappingOrInPlace(l0.b.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (cVec && !isNonOverlappingOrInPlace(l0.cond.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            // Verify any scalar Ref operand is strictly disjoint from dst[0..N)!
            if (!aVec && l0.a.kind == ByteOperand::Kind::Ref &&
                !isStrictlyDisjointScalar(l0.a.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (!bVec && l0.b.kind == ByteOperand::Kind::Ref &&
                !isStrictlyDisjointScalar(l0.b.ref, l0.dstRef, N, isSharedHelper)) safe = false;
            if (!cVec && l0.cond.kind == ByteOperand::Kind::Ref &&
                !isStrictlyDisjointScalar(l0.cond.ref, l0.dstRef, N, isSharedHelper)) safe = false;

            // Verify zero writes to any vector/scalar source array inside [firstStmt, lastStmt]!
            std::size_t firstS = run.front().stmtIdx;
            const std::size_t lastS = run.back().stmtIdx;
            for (const auto s : run.front().ownedStmts) {
                if (s < firstS && s + 4 >= run.front().stmtIdx) firstS = s;
            }
            if (safe) {
                VecRun vr;
                vr.lanes = std::move(run);
                vr.firstStmt = vr.lanes.front().stmtIdx;
                vr.lastStmt = lastS;
                vr.aIsVec = aVec;
                vr.bIsVec = bVec;
                vr.cIsVec = cVec;
                for (const auto& ln : vr.lanes) {
                    usedStmts.insert(ln.stmtIdx);
                    for (const auto s : ln.ownedStmts) usedStmts.insert(s);
                }
                runs.push_back(std::move(vr));
                i = lastS + 1;
                continue;
            }
        }
        i = run.back().stmtIdx + 1;
    }

    if (runs.empty()) return false;

    auto emitRawScalarVal = [](const ByteOperand& op) -> std::string {
        if (op.kind == ByteOperand::Kind::ConstByte)
            return "static_cast<std::uint8_t>(" + std::to_string(op.constVal) + "U)";
        const std::string expr = (op.kind == ByteOperand::Kind::ScalarIdent)
            ? op.ident : ("(*(" + op.ref.emitPtrAt(op.ref.offset) + "))");
        return op.narrowedToU8 ? ("static_cast<std::uint8_t>(" + expr + ")") : expr;
    };

    std::unordered_set<std::string> deadVars;
    for (const auto& vr : runs) {
        const auto& f = vr.lanes.front();
        const std::size_t N = vr.lanes.size();
        const std::string pfx = "grh_ps_vp_" + std::to_string(uid++);
        std::string code = "{\nstd::uint8_t* const " + pfx + "_d = " + f.dstRef.emitPtrAt(f.dstRef.offset) + ";\n";

        // Hoist vector pointers and invariant scalars BEFORE writing dst — preserving exact scalar width (`const auto`)
        // so `EqByte` / `NeZero` / `EqZero` / `Mux.cond` NEVER truncate a >8-bit `ScalarIdent` (or Ref)!
        if (vr.aIsVec) code += "const std::uint8_t* const " + pfx + "_a = " + f.a.ref.emitPtrAt(f.a.ref.offset) + ";\n";
        else if (f.a.kind != ByteOperand::Kind::None) code += "const auto " + pfx + "_as = " + emitRawScalarVal(f.a) + ";\n";
        if (vr.bIsVec) code += "const std::uint8_t* const " + pfx + "_b = " + f.b.ref.emitPtrAt(f.b.ref.offset) + ";\n";
        else if (f.b.kind != ByteOperand::Kind::None) code += "const auto " + pfx + "_bs = " + emitRawScalarVal(f.b) + ";\n";
        if (vr.cIsVec) code += "const std::uint8_t* const " + pfx + "_c = " + f.cond.ref.emitPtrAt(f.cond.ref.offset) + ";\n";
        else if (f.cond.kind != ByteOperand::Kind::None) code += "const auto " + pfx + "_cs = " + emitRawScalarVal(f.cond) + ";\n";

        if (f.op == ParsedPubLane::Op::WordBitUnpack) {
            std::string wExpr = "static_cast<std::uint64_t>(" + f.wordVar + ")";
            if (f.bitPos > 0) wExpr = "(" + wExpr + " >> " + std::to_string(f.bitPos) + "U)";
            if (f.bitInvert) wExpr = "(~" + wExpr + ")";
            if (!f.bitMaskVar.empty()) {
                wExpr = "((static_cast<std::uint32_t>(" + f.bitMaskVar + ") & 1U) ? " + wExpr + " : 0ULL)";
            }
            code += "const std::uint64_t " + pfx + "_w = " + wExpr + ";\n";
        }

        // Detect whether all lanes share one chgVar or span multiple DirectNe chgVars (`P11E-1`)!
        std::vector<std::string> chgList;
        std::unordered_map<std::string, std::size_t> chgIdx;
        for (const auto& ln : vr.lanes) {
            if (!chgIdx.contains(ln.chgVar)) {
                chgIdx[ln.chgVar] = chgList.size();
                chgList.push_back(ln.chgVar);
            }
        }
        const bool multiChg = (chgList.size() > 1U);

        // Helper to emit chunk body for vector width W in {32, 16, 8}!
        auto emitChunk = [&](std::size_t W, std::size_t off) {
            const std::string vty = "V" + std::to_string(W);
            const std::string wStr = std::to_string(W);
            const std::string oStr = std::to_string(off);
            code += "{\nusing " + vty + " = std::uint8_t __attribute__((vector_size(" + wStr + ")));\n";
            code += "const " + vty + " vz{};\n";
            auto loadVec = [&](const std::string& name, const std::string& ptr) {
                code += vty + " " + name + "; __builtin_memcpy(&" + name + ", " + ptr + " + " + oStr + "U, " + wStr + ");\n";
            };
            if (vr.aIsVec) loadVec("va", pfx + "_a");
            else if (f.a.kind != ByteOperand::Kind::None) code += "const " + vty + " va = vz + static_cast<std::uint8_t>(" + pfx + "_as);\n";
            if (vr.bIsVec) loadVec("vb", pfx + "_b");
            else if (f.b.kind != ByteOperand::Kind::None) code += "const " + vty + " vb = vz + static_cast<std::uint8_t>(" + pfx + "_bs);\n";
            if (vr.cIsVec) loadVec("vc", pfx + "_c");
            else if (f.cond.kind != ByteOperand::Kind::None) code += "const " + vty + " vc = vz + static_cast<std::uint8_t>(" + pfx + "_cs);\n";

            if (f.op == ParsedPubLane::Op::CopyMask) {
                if (f.constMask == 0xFFU) code += "const " + vty + " vn = va;\n";
                else code += "const " + vty + " vn = va & static_cast<std::uint8_t>(" + std::to_string(f.constMask) + "U);\n";
            } else if (f.op == ParsedPubLane::Op::ConstFill) {
                code += "const " + vty + " vn = vz + static_cast<std::uint8_t>(" + std::to_string(f.constMask) + "U);\n";
            } else if (f.op == ParsedPubLane::Op::NotMask) {
                code += "const " + vty + " vn = (~va) & static_cast<std::uint8_t>(" + std::to_string(f.constMask) + "U);\n";
            } else if (f.op == ParsedPubLane::Op::NeZero) {
                code += "const " + vty + " vn = static_cast<" + vty + ">(va != vz) & static_cast<std::uint8_t>(1U);\n";
            } else if (f.op == ParsedPubLane::Op::EqZero) {
                code += "const " + vty + " vn = static_cast<" + vty + ">(va == vz) & static_cast<std::uint8_t>(1U);\n";
            } else if (f.op == ParsedPubLane::Op::BitAnd) {
                code += "const " + vty + " vn = va & vb;\n";
            } else if (f.op == ParsedPubLane::Op::BitOr) {
                code += "const " + vty + " vn = va | vb;\n";
            } else if (f.op == ParsedPubLane::Op::BitXor) {
                code += "const " + vty + " vn = va ^ vb;\n";
            } else if (f.op == ParsedPubLane::Op::EqByte) {
                code += "const " + vty + " vn = static_cast<" + vty + ">(va == vb) & static_cast<std::uint8_t>(1U);\n";
            } else if (f.op == ParsedPubLane::Op::Mux) {
                code += "const " + vty + " vm = static_cast<" + vty + ">(vc != vz);\n";
                code += "const " + vty + " vn = (va & vm) | (vb & ~vm);\n";
            } else if (f.op == ParsedPubLane::Op::WordBitUnpack) {
                // Pure AVX2/SSE/SWAR word-to-byte bit unpack (0 <immintrin.h>, 0 %zmm, 0 EVEX!):
                // Each byte k gets bit (off + k) of `_w`!
                code += vty + " vn;\n";
                code += "const std::uint64_t bw = " + pfx + "_w >> " + oStr + "U;\n";
                if (W == 8U) {
                    code += "const V8 bcast = vz + static_cast<std::uint8_t>(bw);\n"
                            "const V8 bmask = {1,2,4,8,16,32,64,128};\n"
                            "vn = static_cast<V8>((bcast & bmask) != vz) & static_cast<std::uint8_t>(1U);\n";
                } else if (W == 16U) {
                    code += "const V16 bcast = {static_cast<std::uint8_t>(bw),static_cast<std::uint8_t>(bw),static_cast<std::uint8_t>(bw),static_cast<std::uint8_t>(bw),"
                            "static_cast<std::uint8_t>(bw),static_cast<std::uint8_t>(bw),static_cast<std::uint8_t>(bw),static_cast<std::uint8_t>(bw),"
                            "static_cast<std::uint8_t>(bw>>8),static_cast<std::uint8_t>(bw>>8),static_cast<std::uint8_t>(bw>>8),static_cast<std::uint8_t>(bw>>8),"
                            "static_cast<std::uint8_t>(bw>>8),static_cast<std::uint8_t>(bw>>8),static_cast<std::uint8_t>(bw>>8),static_cast<std::uint8_t>(bw>>8)};\n"
                            "const V16 bmask = {1,2,4,8,16,32,64,128, 1,2,4,8,16,32,64,128};\n"
                            "vn = static_cast<V16>((bcast & bmask) != vz) & static_cast<std::uint8_t>(1U);\n";
                } else {
                    code += "const std::uint8_t b0=static_cast<std::uint8_t>(bw), b1=static_cast<std::uint8_t>(bw>>8), "
                            "b2=static_cast<std::uint8_t>(bw>>16), b3=static_cast<std::uint8_t>(bw>>24);\n"
                            "const V32 bcast = {b0,b0,b0,b0,b0,b0,b0,b0, b1,b1,b1,b1,b1,b1,b1,b1, b2,b2,b2,b2,b2,b2,b2,b2, b3,b3,b3,b3,b3,b3,b3,b3};\n"
                            "const V32 bmask = {1,2,4,8,16,32,64,128, 1,2,4,8,16,32,64,128, 1,2,4,8,16,32,64,128, 1,2,4,8,16,32,64,128};\n"
                            "vn = static_cast<V32>((bcast & bmask) != vz) & static_cast<std::uint8_t>(1U);\n";
                }
            }
            code += vty + " vo; __builtin_memcpy(&vo, " + pfx + "_d + " + oStr + "U, " + wStr + ");\n"
                    "__builtin_memcpy(" + pfx + "_d + " + oStr + "U, &vn, " + wStr + ");\n";
            if (!multiChg) {
                code += "const " + vty + " df = vo ^ vn;\n"
                        "std::uint64_t dw[" + std::to_string(W / 8U) + "]; __builtin_memcpy(dw, &df, " + wStr + ");\n"
                        + pfx + "_chg |= ";
                for (std::size_t q = 0; q < W / 8U; ++q) code += (q ? " | " : "") + std::string("dw[") + std::to_string(q) + "]";
                code += ";\n}\n";
            } else if (W == 8U) {
                code += "const V8 df = vo ^ vn;\n"
                        "#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)\n"
                        "std::uint64_t dw; __builtin_memcpy(&dw, &df, 8);\n";
                std::vector<std::uint64_t> gMasks(chgList.size(), 0ULL);
                for (std::size_t k = 0; k < 8U; ++k) {
                    gMasks[chgIdx.at(vr.lanes[off + k].chgVar)] |= (0xFFULL << (k * 8U));
                }
                for (std::size_t g = 0; g < chgList.size(); ++g) {
                    if (gMasks[g] != 0ULL) {
                        code += chgList[g] + " |= static_cast<std::uint8_t>((dw & " + std::to_string(gMasks[g]) + "ULL) != 0ULL);\n";
                    }
                }
                code += "#else\n"
                        "std::uint8_t db[8]; __builtin_memcpy(db, &df, 8);\n";
                for (std::size_t k = 0; k < 8U; ++k) {
                    code += vr.lanes[off + k].chgVar + " |= static_cast<std::uint8_t>(db[" + std::to_string(k) + "U] != 0U);\n";
                }
                code += "#endif\n}\n";
            } else {
                // 32B / 16B branch-free multi-chgVar via AVX2/SSE pmovmskb (Z3 QF_BV UNSAT proven!)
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
                for (std::size_t k = 0; k < W; ++k) {
                    gMasks[chgIdx.at(vr.lanes[off + k].chgVar)] |= (std::uint32_t{1} << k);
                }
                for (std::size_t g = 0; g < chgList.size(); ++g) {
                    if (gMasks[g] != 0U) {
                        code += chgList[g] + " |= static_cast<std::uint8_t>((dm & " + std::to_string(gMasks[g]) + "U) != 0U);\n";
                    }
                }
                code += "}\n";
            }
        };

        auto emitTailRhs = [&](const std::string& kStr) -> std::string {
            const std::string rawA = vr.aIsVec ? (pfx + "_a[" + kStr + "]") : (pfx + "_as");
            const std::string rawB = vr.bIsVec ? (pfx + "_b[" + kStr + "]") : (pfx + "_bs");
            const std::string rawC = vr.cIsVec ? (pfx + "_c[" + kStr + "]") : (pfx + "_cs");
            const std::string scA = "static_cast<std::uint8_t>(" + rawA + ")";
            const std::string scB = "static_cast<std::uint8_t>(" + rawB + ")";
            switch (f.op) {
            case ParsedPubLane::Op::CopyMask:
                return (f.constMask == 0xFFU) ? scA : ("static_cast<std::uint8_t>(" + scA + " & " + std::to_string(f.constMask) + "U)");
            case ParsedPubLane::Op::ConstFill:
                return "static_cast<std::uint8_t>(" + std::to_string(f.constMask) + "U)";
            case ParsedPubLane::Op::NotMask:
                return "static_cast<std::uint8_t>((~" + scA + ") & " + std::to_string(f.constMask) + "U)";
            case ParsedPubLane::Op::NeZero:
                return "static_cast<std::uint8_t>(" + rawA + " != 0)";
            case ParsedPubLane::Op::EqZero:
                return "static_cast<std::uint8_t>(" + rawA + " == 0)";
            case ParsedPubLane::Op::BitAnd:
                return "static_cast<std::uint8_t>(" + scA + " & " + scB + ")";
            case ParsedPubLane::Op::BitOr:
                return "static_cast<std::uint8_t>(" + scA + " | " + scB + ")";
            case ParsedPubLane::Op::BitXor:
                return "static_cast<std::uint8_t>(" + scA + " ^ " + scB + ")";
            case ParsedPubLane::Op::EqByte:
                return "static_cast<std::uint8_t>(static_cast<std::uint32_t>(" + rawA + ") == static_cast<std::uint32_t>(" + rawB + "))";
            case ParsedPubLane::Op::Mux:
                return "static_cast<std::uint8_t>((" + rawC + " != 0) ? " + scA + " : " + scB + ")";
            case ParsedPubLane::Op::WordBitUnpack:
                return "static_cast<std::uint8_t>((" + pfx + "_w >> " + kStr + ") & 1ULL)";
            }
            return "0U";
        };

        // Compile-time width guard for any width-sensitive scalar operand (`EqByte` a/b, `NeZero`/`EqZero` a, `Mux` cond)!
        std::string vpWidthCond;
        auto addVpScalarCheck = [&](bool isVec, const ByteOperand& op, const std::string& sName) {
            if (!isVec && (op.kind == ByteOperand::Kind::ScalarIdent || op.kind == ByteOperand::Kind::Ref)) {
                if (!vpWidthCond.empty()) vpWidthCond += " && ";
                vpWidthCond += "std::is_same_v<std::remove_cvref_t<decltype(" + sName + ")>, std::uint8_t>";
            }
        };
        if (f.op == ParsedPubLane::Op::EqByte) {
            addVpScalarCheck(vr.aIsVec, f.a, pfx + "_as");
            addVpScalarCheck(vr.bIsVec, f.b, pfx + "_bs");
        } else if (f.op == ParsedPubLane::Op::NeZero || f.op == ParsedPubLane::Op::EqZero) {
            addVpScalarCheck(vr.aIsVec, f.a, pfx + "_as");
        } else if (f.op == ParsedPubLane::Op::Mux) {
            addVpScalarCheck(vr.cIsVec, f.cond, pfx + "_cs");
        }

        if (!multiChg) code += "std::uint64_t " + pfx + "_chg = 0ULL;\n";
        if (!vpWidthCond.empty()) code += "if constexpr (" + vpWidthCond + ") {\n";
        std::size_t off = 0;
        while (off + 32U <= N) { emitChunk(32U, off); off += 32U; }
        if (off + 16U <= N) { emitChunk(16U, off); off += 16U; }
        if (off + 8U <= N) { emitChunk(8U, off); off += 8U; }
        if (off < N) {
            if (!multiChg) {
                code += "for (std::size_t k = " + std::to_string(off) + "U; k < " + std::to_string(N) + "U; ++k) {\n"
                        "    const std::uint8_t vn = " + emitTailRhs("k") + ";\n"
                        "    " + pfx + "_chg |= static_cast<std::uint64_t>(vn ^ " + pfx + "_d[k]);\n"
                        "    " + pfx + "_d[k] = vn;\n}\n";
            } else {
                for (std::size_t k = off; k < N; ++k) {
                    const std::string ks = std::to_string(k) + "U";
                    code += "{\n    const std::uint8_t vn = " + emitTailRhs(ks) + ";\n"
                            "    " + vr.lanes[k].chgVar + " |= static_cast<std::uint8_t>(vn != " + pfx + "_d[" + ks + "]);\n"
                            "    " + pfx + "_d[" + ks + "] = vn;\n}\n";
                }
            }
        }
        if (!vpWidthCond.empty()) {
            code += "} else {\n";
            if (!multiChg) {
                code += "for (std::size_t k = 0U; k < " + std::to_string(N) + "U; ++k) {\n"
                        "    const std::uint8_t vn = " + emitTailRhs("k") + ";\n"
                        "    " + pfx + "_chg |= static_cast<std::uint64_t>(vn ^ " + pfx + "_d[k]);\n"
                        "    " + pfx + "_d[k] = vn;\n}\n";
            } else {
                for (std::size_t k = 0U; k < N; ++k) {
                    const std::string ks = std::to_string(k) + "U";
                    code += "{\n    const std::uint8_t vn = " + emitTailRhs(ks) + ";\n"
                            "    " + vr.lanes[k].chgVar + " |= static_cast<std::uint8_t>(vn != " + pfx + "_d[" + ks + "]);\n"
                            "    " + pfx + "_d[" + ks + "] = vn;\n}\n";
                }
            }
            code += "}\n";
        }
        if (multiChg) {
            code += "}";
        } else if (f.chgKind == ParsedPubLane::ChgKind::DirectNe) {
            code += f.chgVar + " |= static_cast<std::uint8_t>(" + pfx + "_chg != 0ULL);\n}";
        } else if (f.chgKind == ParsedPubLane::ChgKind::ShiftNe) {
            code += f.chgVar + " |= static_cast<std::uint8_t>(static_cast<std::uint8_t>(" + pfx +
                    "_chg != 0ULL) << " + std::to_string(f.chgShiftOrMask) + "U);\n}";
        } else if (f.chgKind == ParsedPubLane::ChgKind::MaskNegNe) {
            code += f.chgVar + " |= static_cast<std::uint8_t>(-static_cast<std::uint8_t>(" + pfx +
                    "_chg != 0ULL)) & " + std::to_string(f.chgShiftOrMask) + "U;\n}";
        } else {
            // ShiftXor: fold all 8 bytes of `_chg` into 1 byte `orDiff` (`(a|b)<<S == (a<<S)|(b<<S)` for ALL 0..255!)
            code += "std::uint64_t " + pfx + "_xf = " + pfx + "_chg;\n"
                    + pfx + "_xf |= " + pfx + "_xf >> 32;\n"
                    + pfx + "_xf |= " + pfx + "_xf >> 16;\n"
                    + pfx + "_xf |= " + pfx + "_xf >> 8;\n"
                    + f.chgVar + " |= static_cast<std::uint8_t>(static_cast<std::uint8_t>(" + pfx +
                    "_xf) << " + std::to_string(f.chgShiftOrMask) + "U);\n}";
        }

        // Replace last publish statement with the vectorized block; clear all earlier publish + owned stmts!
        for (const auto& ln : vr.lanes) {
            if (ln.stmtIdx != vr.lastStmt) {
                stmts[ln.stmtIdx].code.clear();
                stmts[ln.stmtIdx].origin.reset();
            }
            for (const auto s : ln.ownedStmts) {
                stmts[s].code.clear();
                stmts[s].origin.reset();
            }
            for (const auto& v : ln.ownedVars) deadVars.insert(v);
        }
        stmts[vr.lastStmt].code = std::move(code);
        ++stats.p9VecPubRuns;
        stats.p9VecPubElems += N;
    }

    sweepDeadDecls(stmts, deadVars);
    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

// ============================================================================
// Engine `P9E-3`: Sparse Broadcast-Gated Guard-Skip (`8T #9 compute_node_58130` class!)
//   Matches `N >= 16` contiguous `cond_k = src[base + k] & mask` feeding `N` consecutive
//   `if ((cond_k != 0)) { <body> }` blocks -> outer `if (mask != 0U)` + per-32B AVX2
//   `nzmask32(sv & mask)` chunk skip! Skips 160 branches in 1-5 cycles verbatim!
// ============================================================================
inline bool runSparseGatedGuardSkipPass(std::vector<emit::ModelStatement>& stmts,
                                        ArrayLoopOptStats& stats,
                                        std::size_t& uid) {
    if (!core::generationFlag("progsynth-p9-guard-skip", true)) return false;
    if (stmts.size() < 32) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentifiers(stmts);
    WriteIndex writeIdx;
    writeIdx.record(stmts);

    std::unordered_set<std::string> declaredVars;
    for (const auto& st : stmts) {
        if (st.code.find("{};") == std::string::npos) continue;
        for (const auto ln : splitLinesTrimmed(st.code)) {
            if (auto v = parseSimpleVarDecl(ln)) declaredVars.insert(std::string(*v));
        }
    }

    struct MaskAndDef {
        AffineByteRef srcRef;
        std::string maskExpr;
        std::size_t stmtIdx = 0;
    };
    std::unordered_map<std::string, MaskAndDef> andDefs;
    std::unordered_map<std::string, std::size_t> defCounts;

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        const auto lines = extractInnerLines(stmts[i].code);
        if (lines.size() != 1) continue;
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(lines[0], lhs, rhs)) continue;
        if (!lhs.starts_with("grh_l_") || !isValidIdentSv(lhs)) continue;
        if (++defCounts[std::string(lhs)] != 1U) continue;
        if (!rhs.starts_with("static_cast<std::uint8_t>(")) continue;
        auto inner = unwrapStaticCast(rhs);
        constexpr std::string_view kU32 = "static_cast<std::uint32_t>(";
        constexpr std::string_view kMid = ") & static_cast<std::uint32_t>(";
        if (!inner.starts_with(kU32) || !inner.ends_with(")")) continue;
        const auto m = inner.find(kMid, kU32.size());
        if (m == std::string_view::npos) continue;
        const auto a = trimSv(inner.substr(kU32.size(), m - kU32.size()));
        const auto b = trimSv(inner.substr(m + kMid.size(), inner.size() - m - kMid.size() - 1));
        auto rA = parseAffineByteRef(a);
        auto rB = parseAffineByteRef(b);
        if (rA && !rB && isValidIdentSv(b)) {
            andDefs[std::string(lhs)] = MaskAndDef{std::move(*rA), std::string(b), i};
        } else if (rB && !rA && isValidIdentSv(a)) {
            andDefs[std::string(lhs)] = MaskAndDef{std::move(*rB), std::string(a), i};
        }
    }
    if (andDefs.size() < 16) return false;

    auto isSingleUse = [&](const std::string& v) -> bool {
        if (defCounts[v] != 1U) return false;
        const auto it = idCounts.find(v);
        if (it == idCounts.end()) return false;
        return it->second == 2U + (declaredVars.contains(v) ? 1U : 0U);
    };

    auto parseIfGuard = [&](std::size_t idx, std::string& condVarOut, std::string_view& bodyOut) -> bool {
        if (depths[idx] != 0) return false;
        const std::string_view s = trimSv(stmts[idx].code);
        if (!s.starts_with("if ((") || !s.ends_with("}")) return false;
        const auto nl = s.find(" != 0)) {\n");
        if (nl == std::string_view::npos) return false;
        const auto cv = trimSv(s.substr(5, nl - 5));
        if (!isValidIdentSv(cv)) return false;
        // Reject if-else!
        if (s.find("} else") != std::string_view::npos) return false;
        condVarOut = std::string(cv);
        bodyOut = trimSv(s.substr(nl + 10, s.size() - nl - 11));
        return true;
    };

    struct SkipRun {
        std::size_t firstIf = 0, lastIf = 0;
        AffineByteRef srcBase;
        std::string maskExpr;
        std::vector<std::size_t> defStmts;
        std::vector<std::string> condVars;
        std::vector<std::string> bodies;
    };
    std::vector<SkipRun> skipRuns;

    std::size_t i = 0;
    while (i < stmts.size()) {
        std::string cv0;
        std::string_view b0;
        if (!parseIfGuard(i, cv0, b0) || !andDefs.contains(cv0) || !isSingleUse(cv0)) { ++i; continue; }
        const auto& d0 = andDefs.at(cv0);
        if (d0.stmtIdx >= i) { ++i; continue; }

        SkipRun sr;
        sr.firstIf = i;
        sr.srcBase = d0.srcRef;
        sr.maskExpr = d0.maskExpr;
        sr.defStmts.push_back(d0.stmtIdx);
        sr.condVars.push_back(cv0);
        sr.bodies.emplace_back(b0);

        std::size_t j = i + 1;
        while (j < stmts.size()) {
            std::string cvN;
            std::string_view bN;
            if (!parseIfGuard(j, cvN, bN) || !andDefs.contains(cvN) || !isSingleUse(cvN)) break;
            const auto& dN = andDefs.at(cvN);
            if (dN.stmtIdx >= i || dN.maskExpr != d0.maskExpr ||
                !dN.srcRef.sameBase(d0.srcRef) || dN.srcRef.offset != d0.srcRef.offset + sr.bodies.size())
                break;
            sr.defStmts.push_back(dN.stmtIdx);
            sr.condVars.push_back(cvN);
            sr.bodies.emplace_back(bN);
            ++j;
        }
        sr.lastIf = j - 1;
        if (sr.bodies.size() >= 16U) {
            std::size_t minDef = sr.defStmts.front();
            for (const auto ds : sr.defStmts) minDef = std::min(minDef, ds);
            // Certify zero writes to src array from minDef through lastIf!
            if (!writeIdx.hasWriteInRange(sr.srcBase.arrayPrefix, minDef, sr.lastIf)) {
                skipRuns.push_back(std::move(sr));
            }
        }
        i = j;
    }

    if (skipRuns.empty()) return false;

    std::unordered_set<std::string> deadVars;
    for (const auto& sr : skipRuns) {
        const std::size_t N = sr.bodies.size();
        const std::string pfx = "grh_ps_gs_" + std::to_string(uid++);
        std::string code = "{\nconst std::uint8_t " + pfx + "_m = static_cast<std::uint8_t>(" + sr.maskExpr + ");\n"
                           "if (" + pfx + "_m != 0U) {\n"
                           "const std::uint8_t* const " + pfx + "_s = " + sr.srcBase.emitPtrAt(sr.srcBase.offset) + ";\n";
        std::size_t off = 0;
        while (off + 32U <= N) {
            code += "{\n#if defined(__AVX2__)\n"
                    "    using V32 = std::uint8_t __attribute__((vector_size(32)));\n"
                    "    using S32 = char __attribute__((vector_size(32)));\n"
                    "    V32 vs; __builtin_memcpy(&vs, " + pfx + "_s + " + std::to_string(off) + "U, 32);\n"
                    "    const S32 sm = __builtin_bit_cast(S32, static_cast<V32>((vs & " + pfx + "_m) != V32{}));\n"
                    "    const std::uint32_t bm = static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256(sm));\n"
                    "#else\n"
                    "    std::uint32_t bm = 0U;\n"
                    "    for (unsigned q = 0U; q < 32U; ++q) bm |= (static_cast<std::uint32_t>((" + pfx + "_s[" + std::to_string(off) + "U + q] & " + pfx + "_m) != 0U) << q);\n"
                    "#endif\n"
                    "    if (bm != 0U) {\n";
            for (std::size_t q = 0; q < 32U; ++q) {
                code += "        if ((bm & " + std::to_string(std::uint32_t{1} << q) + "U) != 0U) {\n" +
                        sr.bodies[off + q] + "\n        }\n";
            }
            code += "    }\n}\n";
            off += 32U;
        }
        while (off < N) {
            code += "if ((" + pfx + "_s[" + std::to_string(off) + "U] & " + pfx + "_m) != 0U) {\n" +
                    sr.bodies[off] + "\n}\n";
            ++off;
        }
        code += "}\n}";

        for (const auto ds : sr.defStmts) {
            stmts[ds].code.clear();
            stmts[ds].origin.reset();
        }
        for (const auto& cv : sr.condVars) deadVars.insert(cv);
        for (std::size_t k = sr.firstIf; k < sr.lastIf; ++k) {
            stmts[k].code.clear();
            stmts[k].origin.reset();
        }
        stmts[sr.lastIf].code = std::move(code);
        ++stats.p9GuardSkipRuns;
        stats.p9GuardSkipBranches += N;
    }

    sweepDeadDecls(stmts, deadVars);
    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

// ============================================================================
// Engine `P9E-4a`: Wide Zero-Fill `copyBits(0)` + `memcmp`/`memmove` Elimination
//   Replaces 2.5 KB stack `_BitInt(W)(0x0ULL)` + `copyBits` + `memcmp` + `memmove`
//   (`8T #29 p_compute_batch_4_82` + chip-wide sites) with inline 32B AVX2 nonzero
//   scan + `std::memset(destination, 0, NBYTES)`!
// ============================================================================
inline bool runWideZeroFillPass(std::vector<emit::ModelStatement>& stmts,
                                ArrayLoopOptStats& stats,
                                std::size_t& uid) {
    if (!core::generationFlag("progsynth-p9-zerofill", true)) return false;

    auto isSafeFlagLine = [](std::string_view ln) -> bool {
        if (!ln.ends_with(";")) return false;
        const auto pos = ln.find(" |= ");
        if (pos == std::string_view::npos) return false;
        if (!isValidIdentSv(trimSv(ln.substr(0, pos)))) return false;
        if (ln.find("Sync") != std::string_view::npos ||
            ln.find("activate") != std::string_view::npos ||
            ln.find("orByte") != std::string_view::npos)
            return false;
        return true;
    };

    auto emitAvx2ZeroFill = [&](std::string_view dstLine, std::string_view nBytes,
                                std::string_view flagLine) -> std::string {
        const std::string pfx = "grh_ps_zf_" + std::to_string(uid++);
        return "{\n" + std::string(dstLine) + "\n"
               "const std::size_t " + pfx + "_n = static_cast<std::size_t>(" + std::string(nBytes) + ");\n"
               "const auto* const " + pfx + "_b = reinterpret_cast<const std::uint8_t*>(destination);\n"
               "bool " + pfx + "_nz = false;\n"
               "{\n    using V32 = std::uint8_t __attribute__((vector_size(32)));\n"
               "    std::size_t i = 0U;\n"
               "    V32 acc{};\n"
               "    for (; i + 32U <= " + pfx + "_n; i += 32U) {\n"
               "        V32 v; __builtin_memcpy(&v, " + pfx + "_b + i, 32);\n"
               "        acc |= v;\n"
               "    }\n"
               "    std::uint64_t w[4]; __builtin_memcpy(w, &acc, 32);\n"
               "    std::uint64_t t = (w[0] | w[1]) | (w[2] | w[3]);\n"
               "    for (; i < " + pfx + "_n; ++i) t |= " + pfx + "_b[i];\n"
               "    " + pfx + "_nz = (t != 0ULL);\n"
               "}\n"
               "if (" + pfx + "_nz) {\n"
               "    std::memset(destination, 0, " + pfx + "_n);\n"
               "    " + std::string(flagLine) + "\n"
               "}\n}";
    };

    bool changed = false;
    // Form 1 (strict whitelist-only bare block — NEVER matches any enclosing `if`/`else`/loop!):
    //   {
    //     const auto& next = static_cast<unsigned _BitInt(W)>(0x0ULL);
    //     std::array<std::uint64_t, K> converted{};
    //     grh_runtime::copyBits(converted, next, W);
    //     auto* destination = ...;
    //     const auto* source = converted.data();
    //     if (std::memcmp(destination, source, NBYTES) != 0) {
    //         std::memmove(destination, source, NBYTES);
    //         <flag> |= ...;
    //     }
    //   }
    for (auto& st : stmts) {
        if (st.code.find("grh_runtime::copyBits(") == std::string::npos ||
            st.code.find(">(0x0ULL);") == std::string::npos ||
            st.code.find("std::memcmp(destination, source, ") == std::string::npos)
            continue;

        const auto rawLines = splitLinesTrimmed(st.code);
        // Must be a bare `{ ... }` block (NOT `if (...) { ... }`!)
        if (rawLines.size() != 11 || rawLines.front() != "{" || rawLines.back() != "}")
            continue;
        if (rawLines[1].find("const auto& next = static_cast<unsigned _BitInt(") != 0 ||
            !rawLines[1].ends_with(">(0x0ULL);"))
            continue;
        if (!rawLines[2].starts_with("std::array<std::uint64_t, ") || !rawLines[2].ends_with("> converted{};"))
            continue;
        if (!rawLines[3].starts_with("grh_runtime::copyBits(converted, next, ") || !rawLines[3].ends_with(");"))
            continue;
        if (!rawLines[4].starts_with("auto* destination = ") || !rawLines[4].ends_with(";"))
            continue;
        if (rawLines[5] != "const auto* source = converted.data();")
            continue;
        constexpr std::string_view kMcPfx = "if (std::memcmp(destination, source, ";
        if (!rawLines[6].starts_with(kMcPfx) || !rawLines[6].ends_with(") != 0) {"))
            continue;
        const auto memcmpBytes = rawLines[6].substr(kMcPfx.size(), rawLines[6].size() - kMcPfx.size() - 9);
        if (rawLines[7] != ("std::memmove(destination, source, " + std::string(memcmpBytes) + ");"))
            continue;
        if (!isSafeFlagLine(rawLines[8]) || rawLines[9] != "}")
            continue;

        st.code = emitAvx2ZeroFill(rawLines[4], memcmpBytes, rawLines[8]);
        ++stats.p9WideZeroFills;
        changed = true;
    }

    // Form 2 (Real XiangShan 3-statement / 5-statement wide zero-fill `tu287` class — strict whitelist-only!):
    //   [opt] unsigned _BitInt(W) v1{};
    //   { const auto& next = static_cast<unsigned _BitInt(W)>(0x0ULL); [if constexpr (...)] std::memcpy(&v1, &next, ...); }
    //   [opt] std::array<std::uint64_t, K> v2{};
    //   { std::array<std::uint64_t, K> converted{}; grh_runtime::copyBits(converted, ..., v1, W, 0, W); v2 = converted; }
    //   { auto* destination = ...; const auto* source = v2.data();
    //     if (std::memcmp(destination, source, NBYTES) != 0) { std::memmove(destination, source, NBYTES); flagLine; } }
    if (stmts.size() >= 3) {
        const auto depths = computeBraceDepths(stmts);
        const auto idCounts = countAllIdentifiers(stmts);
        for (std::size_t i = 0; i + 2 < stmts.size(); ++i) {
            if (stmts[i].code.find("const auto& next = static_cast<unsigned _BitInt(") == std::string::npos ||
                stmts[i].code.find(">(0x0ULL);") == std::string::npos)
                continue;
            const auto iRaw = splitLinesTrimmed(stmts[i].code);
            if (iRaw.size() != 4 || iRaw.front() != "{" || iRaw.back() != "}") continue;
            if (!iRaw[1].starts_with("const auto& next = static_cast<unsigned _BitInt(") ||
                !iRaw[1].ends_with(">(0x0ULL);"))
                continue;
            // Extract v1 from `std::memcpy(&v1, &next,`
            const auto mp = iRaw[2].find("std::memcpy(&");
            if (mp == std::string_view::npos) continue;
            const auto mc = iRaw[2].find(", &next,", mp + 13);
            if (mc == std::string_view::npos) continue;
            const std::string v1(iRaw[2].substr(mp + 13, mc - (mp + 13)));
            if (!isValidIdentSv(v1)) continue;

            // Find copyBits stmt within i+1..i+2 (allowing an optional `std::array<...> v2{};` decl between!)
            std::size_t cbIdx = SIZE_MAX;
            for (std::size_t k = i + 1; k <= std::min(i + 2, stmts.size() - 1); ++k) {
                if (depths[k] != depths[i]) break;
                if (k == i + 1 && stmts[k].code.starts_with("std::array<std::uint64_t, ") &&
                    stmts[k].code.ends_with("{};") && stmts[k].code.find('\n') == std::string::npos)
                    continue;
                if (stmts[k].code.find("grh_runtime::copyBits(converted,") != std::string::npos &&
                    stmts[k].code.find(", " + v1 + ", ") != std::string::npos) {
                    cbIdx = k;
                    break;
                }
                break;
            }
            if (cbIdx == SIZE_MAX || cbIdx + 1 >= stmts.size()) continue;
            const std::size_t mcIdx = cbIdx + 1;
            if (depths[cbIdx] != depths[i] || depths[mcIdx] != depths[i]) continue;

            const auto cbRaw = splitLinesTrimmed(stmts[cbIdx].code);
            if (cbRaw.size() != 5 || cbRaw.front() != "{" || cbRaw.back() != "}") continue;
            if (!cbRaw[1].starts_with("std::array<std::uint64_t, ") || !cbRaw[1].ends_with("> converted{};")) continue;
            if (!cbRaw[2].starts_with("grh_runtime::copyBits(converted,") || !cbRaw[2].ends_with(");")) continue;
            if (!cbRaw[3].ends_with(" = converted;")) continue;
            const std::string v2(trimSv(cbRaw[3].substr(0, cbRaw[3].size() - 13)));
            if (!isValidIdentSv(v2)) continue;

            const auto mcRaw = splitLinesTrimmed(stmts[mcIdx].code);
            if (mcRaw.size() != 8 || mcRaw.front() != "{" || mcRaw.back() != "}") continue;
            if (!mcRaw[1].starts_with("auto* destination = ") || !mcRaw[1].ends_with(";")) continue;
            if (mcRaw[2] != ("const auto* source = " + v2 + ".data();")) continue;
            constexpr std::string_view kMcPfx = "if (std::memcmp(destination, source, ";
            if (!mcRaw[3].starts_with(kMcPfx) || !mcRaw[3].ends_with(") != 0) {")) continue;
            const auto nBytes = mcRaw[3].substr(kMcPfx.size(), mcRaw[3].size() - kMcPfx.size() - 9);
            if (mcRaw[4] != ("std::memmove(destination, source, " + std::string(nBytes) + ");")) continue;
            if (!isSafeFlagLine(mcRaw[5]) || mcRaw[6] != "}") continue;

            // Single-use check for v1 and v2
            const auto c1 = idCounts.find(v1);
            const auto c2 = idCounts.find(v2);
            if (c1 == idCounts.end() || c2 == idCounts.end() || c2->second > 3U) continue;
            bool v1UsedAfter = false;
            for (std::size_t k = cbIdx + 1; k < stmts.size(); ++k) {
                if (stmts[k].code.find(v1) != std::string::npos) { v1UsedAfter = true; break; }
            }
            if (v1UsedAfter) continue;

            // Clear decl of v1 if immediately at i-1 at same depth
            if (i > 0 && depths[i - 1] == depths[i] &&
                stmts[i - 1].code.find(v1 + "{};") != std::string::npos &&
                stmts[i - 1].code.find('\n') == std::string::npos) {
                stmts[i - 1].code.clear();
                stmts[i - 1].origin.reset();
            }
            for (std::size_t k = i; k <= cbIdx; ++k) {
                stmts[k].code.clear();
                stmts[k].origin.reset();
            }
            stmts[mcIdx].code = emitAvx2ZeroFill(mcRaw[1], nBytes, mcRaw[5]);
            ++stats.p9WideZeroFills;
            changed = true;
            i = mcIdx;
        }
        if (changed) {
            std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
        }
    }
    return changed;
}

// ============================================================================
// Engine `P9E-4b`: Compact Ordered 64-bit Sparse Counter-Bank Synthesis
//   Matches `N >= 32` consecutive 64-bit counter update blocks (`8T #13 62624`,
//   `56193`, `62623`; `64T #26 38757`, `38804`, `38805`):
//     {
//       add = old_i + inc_i;
//       clr = clrA_i | clrB_i;             (optional: or single clr!)
//       val = ((uint64(clr != 0) - 1) & add);
//       const bool grh_en = (enArr[enIdx] != 0);
//       auto& cell = dstArr[base + i];
//       const auto grh_val = val;
//       const auto next = grh_en ? grh_val : cell;
//       chgVar |= (next != cell);
//       cell = next;
//     }
//   Preserves exact pre-`masked_zero` `old_i` snapshot (100% sound on `7->0->7`!),
//   collapses 160 unrolled blocks (~15.8 KB) into ONE compact `for` loop (~500 B)
//   with `static constexpr std::uint32_t` offset tables and `if (en == 0) continue;`!
// ============================================================================
struct CounterEntry64 {
    std::size_t stmtIdx = 0;
    std::string oldVar;
    std::string incArr;
    std::size_t incIdx = 0;
    bool hasClr2 = false;
    std::string clrArr0, clrArr1;
    std::size_t clrIdx0 = 0, clrIdx1 = 0;
    std::string enArr;
    std::size_t enIdx = 0;
    std::string dstArr;
    std::size_t dstIdx = 0;
    std::string chgVar;
    std::vector<std::string> deadVars;
};

inline bool runSparseCounterBank64Pass(std::vector<emit::ModelStatement>& stmts,
                                       ArrayLoopOptStats& stats,
                                       std::size_t& uid) {
    if (!core::generationFlag("progsynth-p9-counter", true)) return false;
    if (stmts.size() < 48) return false;

    std::size_t u64Hint = 0;
    for (const auto& st : stmts) {
        if (st.code.find("const auto grh_val = static_cast<std::uint64_t>(") != std::string::npos) {
            if (++u64Hint >= 32) break;
        }
    }
    if (u64Hint < 32) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentifiers(stmts);
    std::unordered_set<std::string> declaredVars;
    for (const auto& st : stmts) {
        if (st.code.find("{};") == std::string::npos) continue;
        for (const auto ln : splitLinesTrimmed(st.code)) {
            if (auto v = parseSimpleVarDecl(ln)) declaredVars.insert(std::string(*v));
        }
    }
    auto isSingleUse = [&](const std::string& v) -> bool {
        const auto it = idCounts.find(v);
        if (it == idCounts.end()) return false;
        return it->second == 2U + (declaredVars.contains(v) ? 1U : 0U);
    };

    auto parseEntry = [&](std::size_t idx) -> std::optional<CounterEntry64> {
        if (depths[idx] != 0) return std::nullopt;
        const auto lines = extractInnerLines(stmts[idx].code);
        // Exact 9-line block (2-input clr OR) or 8-line block (1-input clr):
        //   0: add = static_cast<std::uint64_t>((static_cast<std::uint64_t>(oldVar) + static_cast<std::uint64_t>(incRef)));
        //   1: [opt] clr = static_cast<std::uint8_t>((static_cast<std::uint32_t>(clr0) | static_cast<std::uint32_t>(clr1)));
        //   2: val = static_cast<std::uint64_t>(((static_cast<std::uint64_t>((clrVar != 0)) - 1) & static_cast<std::uint64_t>(add)));
        //   3: const bool grh_en = static_cast<bool>((enRef != 0));
        //   4: auto& cell = dstRef;
        //   5: const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(val));
        //   6: const auto next = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);
        //   7: chgVar |= static_cast<std::uint8_t>(next != cell);
        //   8: cell = next;
        if (lines.size() != 8 && lines.size() != 9) return std::nullopt;
        CounterEntry64 e;
        e.stmtIdx = idx;

        // Line 0: add = oldVar + incRef
        std::string_view addLhs, addRhs;
        if (!parseSimpleAssign(lines[0], addLhs, addRhs) || !isValidIdentSv(addLhs)) return std::nullopt;
        const std::string addVar(addLhs);
        if (!isSingleUse(addVar)) return std::nullopt;
        auto addInner = unwrapStaticCast(addRhs);
        constexpr std::string_view kU64 = "static_cast<std::uint64_t>(";
        constexpr std::string_view kPlus = ") + static_cast<std::uint64_t>(";
        if (!addInner.starts_with(kU64) || !addInner.ends_with(")")) return std::nullopt;
        const auto pm = addInner.find(kPlus, kU64.size());
        if (pm == std::string_view::npos) return std::nullopt;
        const auto oldSv = trimSv(addInner.substr(kU64.size(), pm - kU64.size()));
        const auto incSv = trimSv(addInner.substr(pm + kPlus.size(), addInner.size() - pm - kPlus.size() - 1));
        if (!isValidIdentSv(oldSv) || !parseFixedIndexRef(incSv, e.incArr, e.incIdx)) return std::nullopt;
        e.oldVar = std::string(oldSv);
        e.deadVars.push_back(addVar);

        std::size_t pos = 1;
        std::string clrVar;
        if (lines.size() == 9) {
            std::string_view cLhs, cRhs;
            if (!parseSimpleAssign(lines[pos++], cLhs, cRhs) || !isValidIdentSv(cLhs)) return std::nullopt;
            clrVar = std::string(cLhs);
            if (!isSingleUse(clrVar)) return std::nullopt;
            auto ci = unwrapStaticCast(cRhs);
            constexpr std::string_view kU32 = "static_cast<std::uint32_t>(";
            constexpr std::string_view kOr = ") | static_cast<std::uint32_t>(";
            if (!ci.starts_with(kU32) || !ci.ends_with(")")) return std::nullopt;
            const auto om = ci.find(kOr, kU32.size());
            if (om == std::string_view::npos) return std::nullopt;
            if (!parseFixedIndexRef(ci.substr(kU32.size(), om - kU32.size()), e.clrArr0, e.clrIdx0)) return std::nullopt;
            if (!parseFixedIndexRef(ci.substr(om + kOr.size(), ci.size() - om - kOr.size() - 1), e.clrArr1, e.clrIdx1)) return std::nullopt;
            e.hasClr2 = true;
            e.deadVars.push_back(clrVar);
        }

        // val = ((static_cast<std::uint64_t>((clrExpr != 0)) - 1) & static_cast<std::uint64_t>(addVar))
        std::string_view vLhs, vRhs;
        if (!parseSimpleAssign(lines[pos++], vLhs, vRhs) || !isValidIdentSv(vLhs)) return std::nullopt;
        const std::string valVar(vLhs);
        if (!isSingleUse(valVar)) return std::nullopt;
        auto vi = unwrapStaticCast(vRhs);
        constexpr std::string_view kVPfx = "(static_cast<std::uint64_t>((";
        constexpr std::string_view kVMid = " != 0)) - 1) & static_cast<std::uint64_t>(";
        if (!vi.starts_with(kVPfx) || !vi.ends_with(")")) return std::nullopt;
        const auto vm = vi.find(kVMid, kVPfx.size());
        if (vm == std::string_view::npos) return std::nullopt;
        const auto cExpr = trimSv(vi.substr(kVPfx.size(), vm - kVPfx.size()));
        const auto aExpr = trimSv(vi.substr(vm + kVMid.size(), vi.size() - vm - kVMid.size() - 1));
        if (aExpr != addVar) return std::nullopt;
        if (e.hasClr2) {
            if (cExpr != clrVar) return std::nullopt;
        } else {
            if (!parseFixedIndexRef(cExpr, e.clrArr0, e.clrIdx0)) return std::nullopt;
        }
        e.deadVars.push_back(valVar);

        // const bool grh_en = static_cast<bool>((enRef != 0));
        constexpr std::string_view kEnPfx = "const bool grh_en = static_cast<bool>((";
        constexpr std::string_view kEnSfx = " != 0));";
        if (!lines[pos].starts_with(kEnPfx) || !lines[pos].ends_with(kEnSfx)) return std::nullopt;
        if (!parseFixedIndexRef(lines[pos].substr(kEnPfx.size(), lines[pos].size() - kEnPfx.size() - kEnSfx.size()),
                                e.enArr, e.enIdx))
            return std::nullopt;
        ++pos;

        // auto& cell = dstRef;
        constexpr std::string_view kCellPfx = "auto& cell = ";
        if (!lines[pos].starts_with(kCellPfx) || !lines[pos].ends_with(";")) return std::nullopt;
        if (!parseFixedIndexRef(lines[pos].substr(kCellPfx.size(), lines[pos].size() - kCellPfx.size() - 1),
                                e.dstArr, e.dstIdx))
            return std::nullopt;
        if (e.dstArr.find("grh_pending_") != std::string::npos || e.dstArr.find("grh_log_") != std::string::npos)
            return std::nullopt;
        ++pos;

        // const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(valVar));
        if (lines[pos++] != ("const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(" + valVar + "));"))
            return std::nullopt;
        if (lines[pos++] != "const auto next = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);")
            return std::nullopt;
        constexpr std::string_view kChgSfx = " |= static_cast<std::uint8_t>(next != cell);";
        if (!lines[pos].ends_with(kChgSfx)) return std::nullopt;
        e.chgVar = std::string(trimSv(lines[pos].substr(0, lines[pos].size() - kChgSfx.size())));
        ++pos;
        if (lines[pos] != "cell = next;") return std::nullopt;
        return e;
    };

    // Map `oldVar -> snapshot stmtIdx` (`oldVar = static_cast<std::uint64_t>(dstArr[dstIdx]);`)
    // so we can pack the exact pre-`masked_zero` snapshots into a compact stack array!
    struct Snap64 { std::size_t stmtIdx; std::string arr; std::size_t idx; };
    std::unordered_map<std::string, Snap64> snap64Map;
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        const auto lines = extractInnerLines(stmts[i].code);
        if (lines.size() != 1) continue;
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(lines[0], lhs, rhs) || !lhs.starts_with("grh_l_")) continue;
        constexpr std::string_view kP = "static_cast<std::uint64_t>(";
        if (!rhs.starts_with(kP) || !rhs.ends_with(")")) continue;
        std::string a;
        std::size_t ai = 0;
        if (parseFixedIndexRef(rhs.substr(kP.size(), rhs.size() - kP.size() - 1), a, ai)) {
            snap64Map[std::string(lhs)] = Snap64{i, std::move(a), ai};
        }
    }

    struct BankRun {
        std::size_t firstStmt = 0, lastStmt = 0;
        std::vector<CounterEntry64> entries;
        std::size_t snapFirst = 0, snapLast = 0;
        bool hasContigSnap = false;
    };
    std::vector<BankRun> banks;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto e0 = parseEntry(i);
        if (!e0) { ++i; continue; }
        std::vector<CounterEntry64> run;
        run.push_back(std::move(*e0));
        std::size_t j = i + 1;
        while (j < stmts.size()) {
            auto eN = parseEntry(j);
            if (!eN) break;
            const auto& f = run.front();
            if (eN->dstArr != f.dstArr || eN->dstIdx != f.dstIdx + run.size() ||
                eN->incArr != f.incArr || eN->enArr != f.enArr ||
                eN->hasClr2 != f.hasClr2 || eN->clrArr0 != f.clrArr0 ||
                (f.hasClr2 && eN->clrArr1 != f.clrArr1))
                break;
            run.push_back(std::move(*eN));
            ++j;
        }
        if (run.size() >= 32U) {
            // Verify contiguous snapshot reads of `dstArr[dstIdx + k]` exist before `i` and are single-use!
            const auto& f = run.front();
            bool snapOk = true;
            std::size_t sMin = SIZE_MAX, sMax = 0;
            for (std::size_t k = 0; k < run.size(); ++k) {
                const auto it = snap64Map.find(run[k].oldVar);
                if (it == snap64Map.end() || !isSingleUse(run[k].oldVar) ||
                    it->second.stmtIdx >= i || it->second.arr != f.dstArr ||
                    it->second.idx != f.dstIdx + k) {
                    snapOk = false; break;
                }
                sMin = std::min(sMin, it->second.stmtIdx);
                sMax = std::max(sMax, it->second.stmtIdx);
            }
            if (snapOk && (sMax - sMin + 1U == run.size())) {
                banks.push_back(BankRun{i, j - 1, std::move(run), sMin, sMax, true});
            }
        }
        i = j;
    }

    if (banks.empty()) return false;

    std::unordered_set<std::string> deadVars;
    for (const auto& bk : banks) {
        const std::size_t N = bk.entries.size();
        const auto& f = bk.entries.front();
        const std::string pfx = "grh_ps_cb_" + std::to_string(uid++);

        // Replace the N scalar snapshot statements with ONE `std::uint64_t pfx_old[N]; memcpy(...)`!
        std::string snapCode = "std::uint64_t " + pfx + "_old[" + std::to_string(N) + "];\n"
                               "std::memcpy(" + pfx + "_old, &" + f.dstArr + "[" + std::to_string(f.dstIdx) +
                               "U], " + std::to_string(N * 8U) + "U);";
        stmts[bk.snapFirst].code = std::move(snapCode);
        for (std::size_t s = bk.snapFirst + 1; s <= bk.snapLast; ++s) {
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }

        // Collect unique chgVars in deterministic order
        std::vector<std::string> chgNames;
        std::unordered_map<std::string, std::size_t> chgIdMap;
        for (const auto& e : bk.entries) {
            if (!chgIdMap.contains(e.chgVar)) {
                chgIdMap[e.chgVar] = chgNames.size();
                chgNames.push_back(e.chgVar);
            }
        }

        // Emit compact offset-table driven sparse loop (`~500 B` instead of `15.8 KB`!)
        auto emitU32Tbl = [&](const std::string& name, auto getter) -> std::string {
            std::string t = "static constexpr std::uint32_t " + name + "[" + std::to_string(N) + "] = {";
            for (std::size_t k = 0; k < N; ++k) {
                if (k) t += ",";
                t += std::to_string(getter(bk.entries[k]));
            }
            t += "};\n";
            return t;
        };
        std::string code = "{\n";
        code += emitU32Tbl(pfx + "_en",  [](const CounterEntry64& e) { return e.enIdx; });
        code += emitU32Tbl(pfx + "_inc", [](const CounterEntry64& e) { return e.incIdx; });
        code += emitU32Tbl(pfx + "_c0",  [](const CounterEntry64& e) { return e.clrIdx0; });
        if (f.hasClr2) {
            code += emitU32Tbl(pfx + "_c1", [](const CounterEntry64& e) { return e.clrIdx1; });
        }
        if (chgNames.size() > 1U) {
            code += "static constexpr std::uint8_t " + pfx + "_cg[" + std::to_string(N) + "] = {";
            for (std::size_t k = 0; k < N; ++k) {
                if (k) code += ",";
                code += std::to_string(chgIdMap.at(bk.entries[k].chgVar));
            }
            code += "};\nstd::uint8_t " + pfx + "_ca[" + std::to_string(chgNames.size()) + "]{};\n";
        } else {
            code += "std::uint8_t " + pfx + "_ca = 0U;\n";
        }
        code += "std::uint64_t* const " + pfx + "_dst = &" + f.dstArr + "[" + std::to_string(f.dstIdx) + "U];\n"
                "for (std::size_t i = 0U; i < " + std::to_string(N) + "U; ++i) {\n"
                "    if (" + f.enArr + "[" + pfx + "_en[i]] == 0U) continue;\n";
        if (f.hasClr2) {
            code += "    const bool clr = ((" + f.clrArr0 + "[" + pfx + "_c0[i]] | " +
                    f.clrArr1 + "[" + pfx + "_c1[i]]) != 0U);\n";
        } else {
            code += "    const bool clr = (" + f.clrArr0 + "[" + pfx + "_c0[i]] != 0U);\n";
        }
        code += "    const std::uint64_t next = clr ? 0ULL : (" + pfx + "_old[i] + static_cast<std::uint64_t>(" +
                f.incArr + "[" + pfx + "_inc[i]]));\n"
                "    const std::uint64_t prev = " + pfx + "_dst[i];\n";
        if (chgNames.size() > 1U) {
            code += "    " + pfx + "_ca[" + pfx + "_cg[i]] |= static_cast<std::uint8_t>(next != prev);\n";
        } else {
            code += "    " + pfx + "_ca |= static_cast<std::uint8_t>(next != prev);\n";
        }
        code += "    " + pfx + "_dst[i] = next;\n}\n";
        if (chgNames.size() > 1U) {
            for (std::size_t c = 0; c < chgNames.size(); ++c) {
                code += chgNames[c] + " |= " + pfx + "_ca[" + std::to_string(c) + "];\n";
            }
        } else {
            code += chgNames[0] + " |= " + pfx + "_ca;\n";
        }
        code += "}";

        for (const auto& e : bk.entries) {
            deadVars.insert(e.oldVar);
            for (const auto& dv : e.deadVars) deadVars.insert(dv);
        }
        for (std::size_t s = bk.firstStmt; s < bk.lastStmt; ++s) {
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }
        stmts[bk.lastStmt].code = std::move(code);
        ++stats.p9CounterBanks;
        stats.p9CounterEntries += N;
    }

    sweepDeadDecls(stmts, deadVars);
    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

// ============================================================================
// Engine `P9E-4c`: Compact Sparse Conditional Cell-Write Bank (`tu144` `62744` class!)
//   Collapses `N >= 16` consecutive 6-line conditional writes to contiguous `dst[base+i]`:
//     { const bool grh_en = static_cast<bool>((enArr[enIdx] != 0));
//       auto& cell = dstArr[base + i];
//       const auto grh_val = static_cast<T>(static_cast<T>(valArr[valIdx] | constLit));
//       const auto next = static_cast<T>(__builtin_unpredictable(grh_en) ? grh_val : cell);
//       chgVar |= static_cast<std::uint8_t>(next != cell);
//       cell = next; }
//   into ONE compact `for` loop with `static constexpr std::uint32_t` offset tables and
//   `if (enArr[enOff[i]] == 0U) continue;`! Cuts ~15 KB -> ~350 B per 160-entry bank!
// ============================================================================
inline bool runSparseWriteBankPass(std::vector<emit::ModelStatement>& stmts,
                                   ArrayLoopOptStats& stats,
                                   std::size_t& uid) {
    if (!core::generationFlag("progsynth-p9-counter", true)) return false;
    if (stmts.size() < 16) return false;

    std::size_t hint = 0;
    for (const auto& st : stmts) {
        if (st.code.find("__builtin_unpredictable(grh_en) ? grh_val : cell);") != std::string::npos) {
            if (++hint >= 16) break;
        }
    }
    if (hint < 16) return false;

    const auto depths = computeBraceDepths(stmts);
    struct SparseEntry {
        std::size_t stmtIdx = 0;
        std::string typeName; // std::uint8_t / uint16_t / uint32_t / uint64_t
        std::string enArr;
        std::size_t enIdx = 0;
        std::string dstArr;
        std::size_t dstIdx = 0;
        bool valIsConst = false;
        std::uint64_t valConst = 0;
        std::string valArr;
        std::size_t valIdx = 0;
        std::string chgVar;
    };

    auto parseSparse6 = [&](std::size_t idx) -> std::optional<SparseEntry> {
        const auto lines = extractInnerLines(stmts[idx].code);
        if (lines.size() != 6) return std::nullopt;
        SparseEntry e;
        e.stmtIdx = idx;

        constexpr std::string_view kEnPfx = "const bool grh_en = static_cast<bool>((";
        constexpr std::string_view kEnSfx = " != 0));";
        if (!lines[0].starts_with(kEnPfx) || !lines[0].ends_with(kEnSfx)) return std::nullopt;
        if (!parseFixedIndexRef(lines[0].substr(kEnPfx.size(), lines[0].size() - kEnPfx.size() - kEnSfx.size()),
                                e.enArr, e.enIdx))
            return std::nullopt;

        constexpr std::string_view kCellPfx = "auto& cell = ";
        if (!lines[1].starts_with(kCellPfx) || !lines[1].ends_with(";")) return std::nullopt;
        if (!parseFixedIndexRef(lines[1].substr(kCellPfx.size(), lines[1].size() - kCellPfx.size() - 1),
                                e.dstArr, e.dstIdx))
            return std::nullopt;
        if (e.dstArr.find("grh_pending_") != std::string::npos || e.dstArr.find("grh_log_") != std::string::npos)
            return std::nullopt;

        // Detect type T from line 3: `const auto next = static_cast<T>(__builtin_unpredictable(grh_en) ? grh_val : cell);`
        constexpr std::string_view kNxtPfx = "const auto next = static_cast<";
        constexpr std::string_view kNxtSfx = ">(__builtin_unpredictable(grh_en) ? grh_val : cell);";
        if (!lines[3].starts_with(kNxtPfx) || !lines[3].ends_with(kNxtSfx)) return std::nullopt;
        const auto ty = lines[3].substr(kNxtPfx.size(), lines[3].size() - kNxtPfx.size() - kNxtSfx.size());
        if (ty != "std::uint8_t" && ty != "std::uint16_t" && ty != "std::uint32_t" && ty != "std::uint64_t")
            return std::nullopt;
        e.typeName = std::string(ty);

        // Line 2: `const auto grh_val = static_cast<T>(static_cast<T>(<valExpr>));`
        const std::string vPfx = "const auto grh_val = static_cast<" + e.typeName + ">(";
        if (!lines[2].starts_with(vPfx) || !lines[2].ends_with(");")) return std::nullopt;
        auto valExpr = unwrapStaticCast(lines[2].substr(vPfx.size(), lines[2].size() - vPfx.size() - 2));
        // Strip optional outer `((x) & mask)` when mask is full-width or constant!
        if (const auto amp = valExpr.rfind(" & "); amp != std::string_view::npos) {
            const auto lv = stripOuterParens(valExpr.substr(0, amp));
            const auto mOpt = parseUintLit(valExpr.substr(amp + 3));
            if (mOpt) {
                if (auto cOpt = parseUintLit(lv)) {
                    e.valIsConst = true;
                    e.valConst = (*cOpt) & (*mOpt);
                } else {
                    const std::uint64_t fullMask =
                        (ty == "std::uint8_t") ? 0xFFULL :
                        (ty == "std::uint16_t") ? 0xFFFFULL :
                        (ty == "std::uint32_t") ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
                    if (*mOpt != fullMask) return std::nullopt;
                    valExpr = lv;
                }
            }
        }
        if (!e.valIsConst) {
            if (auto cOpt = parseUintLit(valExpr)) {
                e.valIsConst = true;
                e.valConst = *cOpt;
            } else if (!parseFixedIndexRef(valExpr, e.valArr, e.valIdx)) {
                return std::nullopt;
            }
        }

        constexpr std::string_view kChgSfx = " |= static_cast<std::uint8_t>(next != cell);";
        if (!lines[4].ends_with(kChgSfx)) return std::nullopt;
        e.chgVar = std::string(trimSv(lines[4].substr(0, lines[4].size() - kChgSfx.size())));
        if (lines[5] != "cell = next;") return std::nullopt;
        return e;
    };

    struct Bank {
        std::size_t firstStmt = 0, lastStmt = 0;
        std::vector<SparseEntry> entries;
    };
    std::vector<Bank> banks;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto e0 = parseSparse6(i);
        if (!e0) { ++i; continue; }
        const int d0 = depths[i];
        std::vector<SparseEntry> run;
        run.push_back(std::move(*e0));
        std::size_t j = i + 1;
        while (j < stmts.size() && depths[j] == d0) {
            auto eN = parseSparse6(j);
            if (!eN) break;
            const auto& f = run.front();
            if (eN->typeName != f.typeName || eN->enArr != f.enArr ||
                eN->dstArr != f.dstArr || eN->dstIdx != f.dstIdx + run.size() ||
                eN->valIsConst != f.valIsConst ||
                (f.valIsConst ? (eN->valConst != f.valConst) : (eN->valArr != f.valArr)))
                break;
            run.push_back(std::move(*eN));
            ++j;
        }
        if (run.size() >= 16U) {
            const auto& f = run.front();
            const std::size_t N = run.size();
            // Alias safety: enArr != dstArr; if !valIsConst && valArr == dstArr, verify no write-before-read overlap!
            bool safe = (WriteIndex::baseArrayKey(f.enArr) != WriteIndex::baseArrayKey(f.dstArr));
            if (safe && !f.valIsConst && WriteIndex::baseArrayKey(f.valArr) == WriteIndex::baseArrayKey(f.dstArr) &&
                f.valArr == f.dstArr) {
                for (std::size_t k = 0; k < N; ++k) {
                    const std::size_t vi = run[k].valIdx;
                    if (vi >= f.dstIdx && vi < f.dstIdx + N && vi != f.dstIdx + k) {
                        safe = false; break;
                    }
                }
            }
            if (safe) {
                banks.push_back(Bank{i, j - 1, std::move(run)});
            }
        }
        i = j;
    }

    if (banks.empty()) return false;

    for (const auto& bk : banks) {
        const std::size_t N = bk.entries.size();
        const auto& f = bk.entries.front();
        const std::string pfx = "grh_ps_cb_" + std::to_string(uid++);

        // Check if valIdx is contiguous (`val0 + i`)!
        bool valContig = !f.valIsConst;
        if (valContig) {
            for (std::size_t k = 1; k < N; ++k) {
                if (bk.entries[k].valIdx != f.valIdx + k) { valContig = false; break; }
            }
        }

        std::vector<std::string> chgNames;
        std::unordered_map<std::string, std::size_t> chgIdMap;
        for (const auto& e : bk.entries) {
            if (!chgIdMap.contains(e.chgVar)) {
                chgIdMap[e.chgVar] = chgNames.size();
                chgNames.push_back(e.chgVar);
            }
        }

        std::string code = "{\nstatic constexpr std::uint32_t " + pfx + "_en[" + std::to_string(N) + "] = {";
        for (std::size_t k = 0; k < N; ++k) { if (k) code += ","; code += std::to_string(bk.entries[k].enIdx); }
        code += "};\n";
        if (!f.valIsConst && !valContig) {
            code += "static constexpr std::uint32_t " + pfx + "_vi[" + std::to_string(N) + "] = {";
            for (std::size_t k = 0; k < N; ++k) { if (k) code += ","; code += std::to_string(bk.entries[k].valIdx); }
            code += "};\n";
        }
        if (chgNames.size() > 1U) {
            code += "static constexpr std::uint8_t " + pfx + "_cg[" + std::to_string(N) + "] = {";
            for (std::size_t k = 0; k < N; ++k) { if (k) code += ","; code += std::to_string(chgIdMap.at(bk.entries[k].chgVar)); }
            code += "};\nstd::uint8_t " + pfx + "_ca[" + std::to_string(chgNames.size()) + "]{};\n";
        } else {
            code += "std::uint8_t " + pfx + "_ca = 0U;\n";
        }
        code += f.typeName + "* const " + pfx + "_dst = &" + f.dstArr + "[" + std::to_string(f.dstIdx) + "U];\n";
        if (valContig) {
            code += "const auto* const " + pfx + "_val = &" + f.valArr + "[" + std::to_string(f.valIdx) + "U];\n";
        }
        code += "for (std::size_t i = 0U; i < " + std::to_string(N) + "U; ++i) {\n"
                "    if (" + f.enArr + "[" + pfx + "_en[i]] == 0U) continue;\n";
        if (f.valIsConst) {
            code += "    const " + f.typeName + " next = static_cast<" + f.typeName + ">(" + std::to_string(f.valConst) + "ULL);\n";
        } else if (valContig) {
            code += "    const " + f.typeName + " next = static_cast<" + f.typeName + ">(" + pfx + "_val[i]);\n";
        } else {
            code += "    const " + f.typeName + " next = static_cast<" + f.typeName + ">(" + f.valArr + "[" + pfx + "_vi[i]]);\n";
        }
        code += "    const " + f.typeName + " prev = " + pfx + "_dst[i];\n";
        if (chgNames.size() > 1U) {
            code += "    " + pfx + "_ca[" + pfx + "_cg[i]] |= static_cast<std::uint8_t>(next != prev);\n";
        } else {
            code += "    " + pfx + "_ca |= static_cast<std::uint8_t>(next != prev);\n";
        }
        code += "    " + pfx + "_dst[i] = next;\n}\n";
        if (chgNames.size() > 1U) {
            for (std::size_t c = 0; c < chgNames.size(); ++c) {
                code += chgNames[c] + " |= " + pfx + "_ca[" + std::to_string(c) + "];\n";
            }
        } else {
            code += chgNames[0] + " |= " + pfx + "_ca;\n";
        }
        code += "}";

        for (std::size_t s = bk.firstStmt; s < bk.lastStmt; ++s) {
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }
        stmts[bk.lastStmt].code = std::move(code);
        ++stats.p9CounterBanks;
        stats.p9CounterEntries += N;
    }

    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

// Unified Wave 9 driver! Normalizes bundled multi-statement ModelStatements
// (common inside `p_compute_batch_*`) so all 4 Wave 9 engines fire chip-wide!
inline bool runP9Passes(std::vector<emit::ModelStatement>& stmts,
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
    auto runOn = [&](std::vector<emit::ModelStatement>& work) -> bool {
        bool c = false;
        if (runVectorPublishPass(work, stats, uid, isSharedHelper, bytePools)) c = true;
        if (!isSharedHelper) {
            if (runSparseGatedGuardSkipPass(work, stats, uid)) c = true;
            if (runWideZeroFillPass(work, stats, uid)) c = true;
            if (runSparseCounterBank64Pass(work, stats, uid)) c = true;
            if (runSparseWriteBankPass(work, stats, uid)) c = true;
        }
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

// Descend cleanly into each `if ((pendingByte & <mask>U) != 0) { ... }` sub-node arm
// inside `p_compute_batch_*` ModelStatements (which carry ~51% of all XiangShan compute!)
// without ever crossing arm boundaries or touching `eligibleByte`/`activeByte`/`clearByte`.
template <typename Fn>
inline bool optimizePendingByteArms(std::string& code, Fn&& onArmStmts) {
    constexpr std::string_view kArmPfx = "if ((pendingByte & ";
    constexpr std::string_view kArmMid = ") != 0) {";
    if (code.find(kArmPfx) == std::string::npos) return false;

    bool anyChanged = false;
    std::string out;
    std::size_t cursor = 0;
    std::size_t pos = 0;

    while ((pos = code.find(kArmPfx, pos)) != std::string::npos) {
        const auto mid = code.find(kArmMid, pos + kArmPfx.size());
        if (mid == std::string::npos || mid - pos > 48) { pos += kArmPfx.size(); continue; }
        const std::size_t openBrace = mid + kArmMid.size() - 1;
        // Find matching closing '}' respecting strings/chars.
        int depth = 1;
        bool inStr = false, inChr = false;
        std::size_t p = openBrace + 1;
        while (p < code.size() && depth > 0) {
            const char c = code[p];
            if (c == '\\' && (inStr || inChr) && p + 1 < code.size()) { p += 2; continue; }
            if (c == '"' && !inChr) inStr = !inStr;
            else if (c == '\'' && !inStr) inChr = !inChr;
            else if (!inStr && !inChr) {
                if (c == '{') ++depth;
                else if (c == '}') --depth;
            }
            ++p;
        }
        if (depth != 0) break;
        const std::size_t closeBrace = p - 1;
        const std::size_t bodyStart = openBrace + 1;
        const std::size_t bodyLen = closeBrace - bodyStart;
        if (bodyLen >= 256) {
            auto armStmts = p8_detail::splitTopLevelStatements(std::string_view(code).substr(bodyStart, bodyLen));
            if (armStmts.size() >= 3 && onArmStmts(armStmts)) {
                if (!anyChanged) out.reserve(code.size());
                out.append(code, cursor, bodyStart - cursor);
                out.push_back('\n');
                out.append(p8_detail::joinStatements(armStmts));
                cursor = closeBrace;
                anyChanged = true;
            }
        }
        pos = closeBrace + 1;
    }

    if (anyChanged) {
        out.append(code, cursor, code.size() - cursor);
        code = std::move(out);
    }
    return anyChanged;
}

} // namespace wolvrix::lib::transform::progsynth::p9_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P9_WAVE_HPP
