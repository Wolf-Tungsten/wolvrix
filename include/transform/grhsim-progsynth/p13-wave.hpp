#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P13_WAVE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P13_WAVE_HPP

// =============================================================================
// Phase-13 Wave 13 Certified Behavioral Synthesis (`GrhSygusCert06`, Z3 5.5.0)
//   - P13E-1 (`-gen-progsynth-p13-pack72`, default 1):
//       Cross-function & single-function Pack72 direct-DPI packing into `arg_1`
//       (238 x 9 = 2,142 B -> 2,144 B with 2 zero pad bytes, exact shift-derived
//       byte order) + Pack56 avoidable intermediate copy elimination.
//   - P13E-3a (`-gen-progsynth-p13-unpack`, default 1):
//       Decode multi-mask arbitrary-bit-offset AVX2 unpack (`vpshufb` + `vpand`
//       + `vpcmpeqb` + `~pmovmskb(cmpeq(vo, vn)) & laneMask`) with exact `!=`
//       vs `^` non-canonical 0..255 soundness and grouped heterogeneous
//       activity-mask coalescing (intra-node only; keeps Decode lanes independent).
//   - P13E-2 (`-gen-progsynth-p13-cam`, default 1):
//       Byte-SIMD associative CAM:
//         Mode A: Reused port-vector CAM (>= 8 ports, >= 8 queries) hoisted once.
//         Mode B: Contiguous entry-vector CAM (>= 8 lanes) with fused publish.
//       Strictly enforces `((vpcmpeqb & 1) & valid & enable)` (`NEG-1` safe!).
//   - P13E-4a (`-gen-progsynth-p13-frame-dotor`, default 1):
//       Dedicated read-only `frame.grh_locals_*` / storage Dot-OR matcher (does
//       NOT broaden `parseAffineByteRef()`) with true 8-byte SWAR/SSE + 16B/32B
//       VEX paths and strict proven-boolean `(0 - bool(s)) & d` gate check
//       (`NEG-4` safe!).
//
// ALL emitted model code is strictly 0 %zmm, 0 %k0..7, and 0 EVEX instructions.
// =============================================================================

#include "core/generation_options.hpp"
#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"
#include "transform/grhsim-progsynth/p8-wave1.hpp"
#include "transform/grhsim-progsynth/p8-wave2.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::progsynth::p13_detail {

using p8_detail::countAllIdentifiers;
using p8_detail::isIdentChar;
using p8_detail::parseUintLit;
using p8_detail::splitLinesTrimmed;
using p8_detail::stripOuterParens;
using p8_detail::trimSv;
using p8_detail::unwrapStaticCast;
using p82_detail::computeBraceDepths;
using p82_detail::extractInnerLines;
using p82_detail::isValidIdentSv;
using p82_detail::parseSimpleAssign;
using p82_detail::parseSimpleVarDecl;
using p82_detail::sweepDeadDecls;

// =============================================================================
// Shared Parsing Helpers (Local to P13 — Never Mutates P8/P82 Matchers!)
// =============================================================================

struct IndexedArrayRef {
    std::string prefix;
    std::size_t index = 0;
};

// Dedicated read-only array reference parser for P13E-1/2/3a/4a.
// Supports `frame.grh_locals_<id>[<idx>]`, `grh_storage_<id>[<idx>]`,
// `grh_state_<id>[<idx>]`, `grh_shadow_<id>[<idx>]`, `grh_ps_snap_<id>[<idx>]`,
// and 2D shadow/state refs like `grh_shadow_187[35][0]` when `allow2D` is true.
inline std::optional<IndexedArrayRef> parseP13ArrayRef(std::string_view sv, bool allowFrame = true,
                                                       bool allow2D = false) {
    sv = trimSv(sv);
    if (!sv.ends_with("]")) return std::nullopt;
    const auto lb = sv.rfind('[');
    if (lb == std::string_view::npos || lb == 0) return std::nullopt;
    const auto idxOpt = parseUintLit(sv.substr(lb + 1, sv.size() - lb - 2));
    if (!idxOpt) return std::nullopt;
    const auto pfx = trimSv(sv.substr(0, lb));
    const bool okPrefix =
        pfx.starts_with("grh_storage_") ||
        pfx.starts_with("grh_state_") ||
        pfx.starts_with("grh_shadow_") ||
        pfx.starts_with("grh_ps_snap_") ||
        (allowFrame && pfx.starts_with("frame.grh_locals_"));
    if (!okPrefix) return std::nullopt;
    if (!allow2D) {
        for (char c : pfx) {
            if (!(isIdentChar(c) || c == '.')) return std::nullopt;
        }
    } else {
        for (char c : pfx) {
            if (!(isIdentChar(c) || c == '.' || c == '[' || c == ']')) return std::nullopt;
        }
    }
    return IndexedArrayRef{std::string(pfx), static_cast<std::size_t>(*idxOpt)};
}

// Count ALL identifiers (not only `grh_*`) so both emitted model TUs and unit tests work seamlessly.
inline std::unordered_map<std::string, std::size_t> countAllIdentsP13(
    const std::vector<emit::ModelStatement>& stmts) {
    std::unordered_map<std::string, std::size_t> counts;
    counts.reserve(stmts.size() * 4 + 64);
    for (const auto& st : stmts) {
        const std::string_view s = st.code;
        std::size_t i = 0;
        while (i < s.size()) {
            const char c = s[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                const std::size_t start = i++;
                while (i < s.size() && isIdentChar(s[i])) ++i;
                ++counts[std::string(s.substr(start, i - start))];
            } else {
                ++i;
            }
        }
    }
    return counts;
}

inline std::shared_ptr<const emit::CppOrigin> mergeStmtOrigins(
    const std::vector<emit::ModelStatement>& stmts,
    std::size_t lo,
    std::size_t hi) {
    for (std::size_t i = lo; i <= hi && i < stmts.size(); ++i) {
        if (stmts[i].origin) return stmts[i].origin;
    }
    return nullptr;
}

// Conservative per-prefix write position table for certifying zero intervening writes.
struct P13WriteIndex {
    std::unordered_map<std::string, std::vector<std::size_t>> writesByPrefix;
    std::vector<std::size_t> barrierStmts;

    void build(const std::vector<emit::ModelStatement>& stmts) {
        writesByPrefix.clear();
        barrierStmts.clear();
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            const auto& code = stmts[i].code;
            if (code.empty()) continue;
            if (code.find("_dpic_") != std::string::npos) {
                barrierStmts.push_back(i);
            }
            // For `grh_progsynth_*` or `memcpy`/`memset`, conservatively mark every referenced
            // storage/state/shadow/frame prefix in this statement as potentially written, rather
            // than poisoning unrelated arrays (e.g., local `_BitInt` assembly `memcpy`s!).
            if (code.find("grh_progsynth_") != std::string::npos ||
                code.find("memcpy(") != std::string::npos ||
                code.find("memset(") != std::string::npos) {
                for (std::string_view pfxTag : {"grh_storage_", "grh_state_", "grh_shadow_", "frame.grh_locals_", "grh_ps_snap_"}) {
                    std::size_t pos = 0;
                    while ((pos = code.find(pfxTag, pos)) != std::string::npos) {
                        std::size_t end = pos + pfxTag.size();
                        while (end < code.size() && isIdentChar(code[end])) ++end;
                        writesByPrefix[code.substr(pos, end - pos)].push_back(i);
                        pos = end;
                    }
                }
            }
            for (const auto ln : splitLinesTrimmed(code)) {
                const auto eq = ln.find(" = ");
                if (eq != std::string_view::npos) {
                    const auto lhs = trimSv(ln.substr(0, eq));
                    if (auto r = parseP13ArrayRef(lhs, /*allowFrame=*/true, /*allow2D=*/true)) {
                        writesByPrefix[r->prefix].push_back(i);
                        // Also record base before first '[' for 2D arrays
                        if (const auto lb = r->prefix.find('['); lb != std::string::npos) {
                            writesByPrefix[r->prefix.substr(0, lb)].push_back(i);
                        }
                    } else if (isValidIdentSv(lhs)) {
                        writesByPrefix[std::string(lhs)].push_back(i);
                    }
                }
            }
        }
    }

    bool hasWriteInOpenRange(const std::string& pfx, std::size_t lo, std::size_t hi,
                             bool checkBarriers = true) const {
        if (lo + 1 >= hi) return false;
        if (checkBarriers) {
            auto itB = std::upper_bound(barrierStmts.begin(), barrierStmts.end(), lo);
            if (itB != barrierStmts.end() && *itB < hi) return true;
        }
        auto checkKey = [&](const std::string& key) -> bool {
            const auto it = writesByPrefix.find(key);
            if (it == writesByPrefix.end()) return false;
            auto pos = std::upper_bound(it->second.begin(), it->second.end(), lo);
            return pos != it->second.end() && *pos < hi;
        };
        if (checkKey(pfx)) return true;
        if (const auto lb = pfx.find('['); lb != std::string::npos) {
            if (checkKey(pfx.substr(0, lb))) return true;
        }
        return false;
    }
};

// Sweep dead `unsigned _BitInt(W) <var>{};` declarations as well as standard scalars.
inline void sweepDeadBitIntDecls(std::vector<emit::ModelStatement>& stmts,
                                 const std::unordered_set<std::string>& deadVars) {
    if (deadVars.empty()) return;
    for (auto& st : stmts) {
        if (st.code.empty() || st.code.find("{};") == std::string::npos) continue;
        const auto lines = splitLinesTrimmed(st.code);
        std::string kept;
        bool removed = false;
        for (const auto ln : lines) {
            bool isDead = false;
            if (auto v = parseSimpleVarDecl(ln); v && deadVars.contains(std::string(*v))) {
                isDead = true;
            } else if (ln.starts_with("unsigned _BitInt(") && ln.ends_with("{};")) {
                const auto rp = ln.find(") ");
                if (rp != std::string_view::npos) {
                    const auto v = trimSv(ln.substr(rp + 2, ln.size() - rp - 5));
                    if (isValidIdentSv(v) && deadVars.contains(std::string(v))) {
                        isDead = true;
                    }
                }
            }
            if (isDead) {
                removed = true;
                continue;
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

// =============================================================================
// ENGINE 1 (P13E-1): Pack72 Direct-DPI Packing (Cross-Function & Single-Function)
//                    + Pack56 Direct-DPI Copy Elimination
// =============================================================================

struct Pack72FieldWrite {
    unsigned byteOff = 0; // 0..8
    unsigned width = 0;   // 1, 2, or 4
    std::string expr;
};

struct ParsedBitInt72Rec {
    std::size_t stmtIdx = 0;
    std::string dstExpr; // e.g. `grh_l_1679165` or `frame.grh_locals_1[0]`
    std::vector<Pack72FieldWrite> fields;
};

// Parse a 9-byte `unsigned _BitInt(72)` record assembly statement:
//   {
//   unsigned _BitInt(72) grh_c_assembly_X = 0;
//   if constexpr (std::endian::native == std::endian::little) {
//   auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_X);
//   grh_bp[0] = static_cast<std::uint8_t>(e0);
//   { const std::uint16_t grh_v = static_cast<std::uint16_t>(e1); std::memcpy(grh_bp + 1, &grh_v, 2); }
//   ...
//   } else { ... }
//   <dstExpr> = static_cast<unsigned _BitInt(72)>(grh_c_assembly_X);
//   }
inline std::optional<ParsedBitInt72Rec> parseBitInt72RecordStmt(const emit::ModelStatement& st,
                                                                std::size_t stmtIdx) {
    if (st.code.find("unsigned _BitInt(72) grh_c_assembly_") == std::string::npos ||
        st.code.find("auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_") == std::string::npos)
        return std::nullopt;

    const auto lines = extractInnerLines(st.code);
    if (lines.size() < 6) return std::nullopt;

    std::size_t bpLine = SIZE_MAX;
    std::size_t elseLine = SIZE_MAX;
    std::string asmName;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].starts_with("unsigned _BitInt(72) grh_c_assembly_") && lines[i].ends_with(" = 0;")) {
            const auto eq = lines[i].find(" = 0;");
            asmName = std::string(trimSv(lines[i].substr(21, eq - 21)));
        }
        if (lines[i].starts_with("auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&")) {
            bpLine = i;
        }
        if (bpLine != SIZE_MAX && elseLine == SIZE_MAX && lines[i] == "} else {") {
            elseLine = i;
        }
    }
    if (asmName.empty() || bpLine == SIZE_MAX || elseLine == SIZE_MAX) return std::nullopt;

    // Last line must be `<dstExpr> = static_cast<unsigned _BitInt(72)>(<asmName>);`
    const std::string expectTail = " = static_cast<unsigned _BitInt(72)>(" + asmName + ");";
    if (!lines.back().ends_with(expectTail)) return std::nullopt;
    const std::string dstExpr(trimSv(lines.back().substr(0, lines.back().size() - expectTail.size())));
    if (dstExpr.empty()) return std::nullopt;

    // Parse all little-endian field writes in `(bpLine, elseLine)` and verify zero byte overlap in [0, 9).
    std::uint16_t coveredMask = 0;
    std::vector<Pack72FieldWrite> fields;
    constexpr std::string_view kU8Mid = "] = static_cast<std::uint8_t>(";
    constexpr std::string_view kU16Pfx = "{ const std::uint16_t grh_v = static_cast<std::uint16_t>(";
    constexpr std::string_view kU32Pfx = "{ const std::uint32_t grh_v = static_cast<std::uint32_t>(";
    constexpr std::string_view kMcpyMid = "); std::memcpy(grh_bp + ";
    for (std::size_t i = bpLine + 1; i < elseLine; ++i) {
        auto ln = lines[i];
        if (ln.starts_with("grh_bp[")) {
            const auto rb = ln.find(kU8Mid);
            if (rb == std::string_view::npos || !ln.ends_with(");")) return std::nullopt;
            const auto offOpt = parseUintLit(ln.substr(7, rb - 7));
            if (!offOpt || *offOpt >= 9ULL) return std::nullopt;
            const unsigned off = static_cast<unsigned>(*offOpt);
            if (coveredMask & (1U << off)) return std::nullopt;
            coveredMask |= static_cast<std::uint16_t>(1U << off);
            const std::size_t exprStart = rb + kU8Mid.size();
            const auto expr = trimSv(ln.substr(exprStart, ln.size() - exprStart - 2U));
            if (expr.empty()) return std::nullopt;
            fields.push_back(Pack72FieldWrite{off, 1U, std::string(expr)});
        } else if (ln.starts_with(kU16Pfx) || ln.starts_with(kU32Pfx)) {
            const bool is16 = ln.starts_with(kU16Pfx);
            const unsigned w = is16 ? 2U : 4U;
            const std::size_t pfxLen = is16 ? kU16Pfx.size() : kU32Pfx.size();
            const auto mid = ln.find(kMcpyMid, pfxLen);
            if (mid == std::string_view::npos) return std::nullopt;
            const auto expr = trimSv(ln.substr(pfxLen, mid - pfxLen));
            const std::string expectEnd = ", &grh_v, " + std::to_string(w) + "); }";
            if (!ln.ends_with(expectEnd)) return std::nullopt;
            const std::size_t offStart = mid + kMcpyMid.size();
            const auto offStr = ln.substr(offStart, ln.size() - offStart - expectEnd.size());
            const auto offOpt = parseUintLit(offStr);
            if (!offOpt || *offOpt + w > 9ULL) return std::nullopt;
            const unsigned off = static_cast<unsigned>(*offOpt);
            for (unsigned b = 0; b < w; ++b) {
                if (coveredMask & (1U << (off + b))) return std::nullopt;
                coveredMask |= static_cast<std::uint16_t>(1U << (off + b));
            }
            if (expr.empty()) return std::nullopt;
            fields.push_back(Pack72FieldWrite{off, w, std::string(expr)});
        } else {
            return std::nullopt;
        }
    }
    if (fields.empty()) return std::nullopt;
    return ParsedBitInt72Rec{stmtIdx, std::move(dstExpr), std::move(fields)};
}

// Emit direct 9-byte little-endian pack into `(<dstPtrExpr> + <byteOff>)`:
// Packs bytes 0..7 into a single `std::uint64_t` (when no field crosses byte 7->8)
// + stores byte 8 directly -> 2 stores total, 0 `_BitInt(72)`, 0 stack spill!
inline std::string emitDirectPack72Rec9(const std::string& dstPtrExpr,
                                        std::size_t byteOff,
                                        const std::vector<Pack72FieldWrite>& fields) {
    bool crosses78 = false;
    bool hasByte8 = false;
    std::string byte8Expr;
    for (const auto& f : fields) {
        if (f.byteOff < 8U && f.byteOff + f.width > 8U) crosses78 = true;
        if (f.byteOff == 8U && f.width == 1U) {
            hasByte8 = true;
            byte8Expr = f.expr;
        }
    }
    std::string out;
    out.reserve(512);
    out += "{\n";
    if (!crosses78) {
        out += "std::uint64_t grh_w0 = 0ULL;\n";
        for (const auto& f : fields) {
            if (f.byteOff >= 8U) continue;
            const char* castTy = (f.width == 1U) ? "std::uint8_t" : (f.width == 2U ? "std::uint16_t" : "std::uint32_t");
            out += "grh_w0 |= (static_cast<std::uint64_t>(static_cast<" + std::string(castTy) + ">(" + f.expr + ")) << " +
                   std::to_string(f.byteOff * 8U) + "U);\n";
        }
        out += "__builtin_memcpy(" + dstPtrExpr + " + " + std::to_string(byteOff) + "U, &grh_w0, 8U);\n";
        out += "(" + dstPtrExpr + ")[" + std::to_string(byteOff + 8U) + "U] = " +
               (hasByte8 ? ("static_cast<std::uint8_t>(" + byte8Expr + ")") : "0U") + ";\n";
    } else {
        out += "__builtin_memset(" + dstPtrExpr + " + " + std::to_string(byteOff) + "U, 0, 9U);\n";
        for (const auto& f : fields) {
            if (f.width == 1U) {
                out += "(" + dstPtrExpr + ")[" + std::to_string(byteOff + f.byteOff) +
                       "U] = static_cast<std::uint8_t>(" + f.expr + ");\n";
            } else {
                const char* castTy = (f.width == 2U) ? "std::uint16_t" : "std::uint32_t";
                out += "{ const " + std::string(castTy) + " grh_v = static_cast<" + std::string(castTy) + ">(" +
                       f.expr + "); __builtin_memcpy(" + dstPtrExpr + " + " +
                       std::to_string(byteOff + f.byteOff) + "U, &grh_v, " + std::to_string(f.width) + "U); }\n";
            }
        }
    }
    out += "}\n";
    return out;
}

// Parse all N 9-byte entries from an `unsigned _BitInt(N*72)` assembly statement.
// Derives exact byte offsets from BOTH little-endian memcpy offsets AND big-endian shifts (`shift == off * 8`),
// handling both unrolled lines and `for (std::size_t grh_mi = ...)` loops!
struct Pack72Slot {
    std::string srcExpr;
    std::size_t byteOff = 0; // exact k * 9
};

struct Pack72AssemblyInfo {
    std::size_t asmStmtIdx = 0;
    std::size_t dpiStmtIdx = 0;
    std::size_t numRecords = 0;
    std::size_t totalBits = 0;
    std::size_t totalBytes = 0;
    std::size_t argWords = 0;
    std::string tmpVar;    // e.g. `grh_l_1679358`
    std::string argVar;    // e.g. `arg_1`
    std::vector<Pack72Slot> slots;
};

inline std::optional<Pack72AssemblyInfo> parsePack72AssemblyAndDpi(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    std::size_t asmIdx) {
    if (depths[asmIdx] != 0) return std::nullopt;
    const auto& code = stmts[asmIdx].code;
    if (code.find("auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_") == std::string::npos ||
        code.find("unsigned _BitInt(72) grh_v = static_cast<unsigned _BitInt(72)>(") == std::string::npos)
        return std::nullopt;

    const auto lines = extractInnerLines(code);
    std::size_t bpLine = SIZE_MAX;
    std::size_t elseLine = SIZE_MAX;
    std::string asmName;
    std::uint64_t asmBits = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].starts_with("unsigned _BitInt(") && lines[i].find("grh_c_assembly_") != std::string_view::npos) {
            const auto rp = lines[i].find(") ");
            const auto eq = lines[i].find(" = 0;");
            if (rp != std::string_view::npos && eq != std::string_view::npos) {
                if (auto w = parseUintLit(lines[i].substr(17, rp - 17))) asmBits = *w;
                asmName = std::string(trimSv(lines[i].substr(rp + 2, eq - rp - 2)));
            }
        }
        if (lines[i].starts_with("auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&")) bpLine = i;
        if (bpLine != SIZE_MAX && elseLine == SIZE_MAX && lines[i] == "} else {") elseLine = i;
    }
    if (asmName.empty() || asmBits == 0 || (asmBits % 72ULL) != 0ULL || bpLine == SIZE_MAX || elseLine == SIZE_MAX)
        return std::nullopt;

    const std::size_t N = static_cast<std::size_t>(asmBits / 72ULL);
    if (N < 16) return std::nullopt;

    // Parse exact shifts from the `else` branch: `<asmName> |= static_cast<unsigned _BitInt(B)>(<src>) << <shift>;`
    // Using the `else` branch guarantees exact shift-derived byte offsets even if the `if` branch has a loop!
    const std::string shiftPfx = asmName + " |= static_cast<unsigned _BitInt(" + std::to_string(asmBits) + ")>(";
    std::vector<Pack72Slot> slots;
    slots.reserve(N);
    std::vector<bool> seenSlot(N, false);
    std::size_t elseEnd = SIZE_MAX;
    for (std::size_t i = elseLine + 1; i < lines.size(); ++i) {
        if (lines[i] == "}") {
            elseEnd = i;
            break;
        }
        auto ln = lines[i];
        if (!ln.starts_with(shiftPfx) || !ln.ends_with(";")) return std::nullopt;
        const auto shPos = ln.rfind(") << ");
        if (shPos == std::string_view::npos || shPos < shiftPfx.size()) return std::nullopt;
        const auto src = trimSv(ln.substr(shiftPfx.size(), shPos - shiftPfx.size()));
        const auto shOpt = parseUintLit(ln.substr(shPos + 5, ln.size() - shPos - 6));
        if (!shOpt || (*shOpt % 72ULL) != 0ULL) return std::nullopt;
        const std::size_t slotIdx = static_cast<std::size_t>(*shOpt / 72ULL);
        if (slotIdx >= N || seenSlot[slotIdx]) return std::nullopt;
        seenSlot[slotIdx] = true;
        slots.push_back(Pack72Slot{std::string(src), slotIdx * 9U});
    }
    if (elseEnd == SIZE_MAX || slots.size() != N) return std::nullopt;

    // Find destination temp var `<tmpVar>` from `std::memcpy(&<tmpVar>, &next, <N*9>)`
    std::string tmpVar;
    const std::string expectBytes = ", &next, " + std::to_string(N * 9U) + ")";
    for (std::size_t i = elseEnd + 1; i < lines.size(); ++i) {
        const auto mp = lines[i].find("std::memcpy(&");
        if (mp != std::string_view::npos) {
            const auto ep = lines[i].find(expectBytes, mp + 13);
            if (ep != std::string_view::npos) {
                tmpVar = std::string(trimSv(lines[i].substr(mp + 13, ep - mp - 13)));
                break;
            }
        }
    }
    if (!isValidIdentSv(tmpVar)) return std::nullopt;

    // Find next non-empty statement at depth 0, which must contain `std::array<std::uint32_t, W> <argVar>{};`
    // and `grh_runtime::dpiPack<asmBits>(<argVar>, ...<tmpVar>...)`!
    std::size_t dpiIdx = asmIdx + 1;
    while (dpiIdx < stmts.size() && stmts[dpiIdx].code.empty()) ++dpiIdx;
    if (dpiIdx >= stmts.size() || depths[dpiIdx] != 0) return std::nullopt;
    const std::string dpiCallPfx = "grh_runtime::dpiPack<" + std::to_string(asmBits) + ">(";
    if (stmts[dpiIdx].code.find(dpiCallPfx) == std::string::npos ||
        stmts[dpiIdx].code.find(tmpVar) == std::string::npos)
        return std::nullopt;

    const auto dpiLines = splitLinesTrimmed(stmts[dpiIdx].code);
    std::string argVar;
    std::size_t argWords = 0;
    bool foundPack = false;
    for (const auto ln : dpiLines) {
        if (ln.starts_with(dpiCallPfx) && ln.ends_with(");")) {
            const auto comma = ln.find(", ", dpiCallPfx.size());
            if (comma == std::string_view::npos) continue;
            const auto av = trimSv(ln.substr(dpiCallPfx.size(), comma - dpiCallPfx.size()));
            auto valExpr = unwrapStaticCast(ln.substr(comma + 2, ln.size() - comma - 4));
            if (isValidIdentSv(av) && valExpr == tmpVar) {
                argVar = std::string(av);
                foundPack = true;
                break;
            }
        }
    }
    if (!foundPack || argVar.empty()) return std::nullopt;

    const std::string arrEnd = "> " + argVar + "{};";
    for (const auto ln : dpiLines) {
        if (ln.starts_with("std::array<std::uint32_t, ") && ln.ends_with(arrEnd)) {
            const auto wOpt = parseUintLit(ln.substr(26, ln.size() - 26 - arrEnd.size()));
            if (wOpt) {
                argWords = static_cast<std::size_t>(*wOpt);
                break;
            }
        }
    }
    const std::size_t totalBytes = N * 9U;
    if (argWords * 4U < totalBytes || argWords * 4U >= totalBytes + 4U) return std::nullopt;

    return Pack72AssemblyInfo{
        asmIdx, dpiIdx, N, static_cast<std::size_t>(asmBits), totalBytes, argWords,
        std::move(tmpVar), std::move(argVar), std::move(slots)};
}

// Cross-function + single-function Pack72 direct-DPI pass.
// Must run on the full `std::vector<emit::ModelFunction>& functions` BEFORE per-function passes!
inline bool runPack72DirectDpiPass(std::vector<emit::ModelFunction>& functions,
                                   ArrayLoopOptStats& stats,
                                   std::size_t& uid) {
    if (!core::generationFlag("progsynth-p13-pack72", true)) return false;

    bool anyChanged = false;
    for (std::size_t f1Idx = 0; f1Idx < functions.size(); ++f1Idx) {
        auto& fn1 = functions[f1Idx];
        if (fn1.isPublic || !fn1.name.starts_with("compute_node_")) continue;

        bool hasHint = false;
        for (const auto& st : fn1.statements) {
            if (st.code.find("grh_runtime::dpiPack<") != std::string::npos) {
                hasHint = true;
                break;
            }
        }
        if (!hasHint) continue;

        const auto depths1 = computeBraceDepths(fn1.statements);
        const auto idCounts1 = countAllIdentsP13(fn1.statements);

        for (std::size_t asmIdx = 0; asmIdx < fn1.statements.size(); ++asmIdx) {
            auto infoOpt = parsePack72AssemblyAndDpi(fn1.statements, depths1, asmIdx);
            if (!infoOpt) continue;
            const auto& info = *infoOpt;

            // Soundness: `tmpVar` must ONLY appear in decl (optional) + asmStmt + dpiStmt!
            // In asmStmt `tmpVar` appears up to 4 times (is_same_v, memcpy, assignment) + 1 in decl + 1 in dpiStmt!
            // Instead of guessing count, verify ZERO occurrences of `tmpVar` in any statement outside decl/asmStmt/dpiStmt!
            bool tmpVarClean = true;
            for (std::size_t k = 0; k < fn1.statements.size(); ++k) {
                if (k == info.asmStmtIdx || k == info.dpiStmtIdx) continue;
                if (fn1.statements[k].code.find(info.tmpVar) == std::string::npos) continue;
                // Only allowed if it's purely the declaration `unsigned _BitInt(B) <tmpVar>{};`
                const auto ls = splitLinesTrimmed(fn1.statements[k].code);
                for (const auto ln : ls) {
                    if (ln.find(info.tmpVar) == std::string_view::npos) continue;
                    const std::string expectDecl =
                        "unsigned _BitInt(" + std::to_string(info.totalBits) + ") " + info.tmpVar + "{};";
                    if (ln != expectDecl) {
                        tmpVarClean = false;
                        break;
                    }
                }
                if (!tmpVarClean) break;
            }
            if (!tmpVarClean) continue;

            // Partition slots into local `_BitInt(72)` vars in `fn1` vs `frame.grh_locals_<F>[idx]`!
            std::unordered_map<std::string, std::size_t> localSlotByteOff;
            bool dupLocalSource = false;
            std::string framePrefix;
            bool mixedFramePrefix = false;
            std::vector<std::pair<std::size_t, std::size_t>> frameIdxToByteOff; // (frameIdx, byteOff)
            std::vector<Pack72Slot> otherSlots;
            for (const auto& sl : info.slots) {
                if (isValidIdentSv(sl.srcExpr)) {
                    if (!localSlotByteOff.emplace(sl.srcExpr, sl.byteOff).second) {
                        dupLocalSource = true;
                        break;
                    }
                } else if (auto fr = parseP13ArrayRef(sl.srcExpr, /*allowFrame=*/true, /*allow2D=*/false);
                           fr && fr->prefix.starts_with("frame.grh_locals_")) {
                    if (framePrefix.empty()) framePrefix = fr->prefix;
                    else if (framePrefix != fr->prefix) mixedFramePrefix = true;
                    frameIdxToByteOff.emplace_back(fr->index, sl.byteOff);
                } else {
                    otherSlots.push_back(sl);
                }
            }
            if (dupLocalSource || mixedFramePrefix) continue;

            // Parse all local `_BitInt(72)` record statements in `fn1` matching `localSlotByteOff`!
            std::unordered_map<std::string, ParsedBitInt72Rec> localRecs;
            for (std::size_t k = 0; k < info.asmStmtIdx; ++k) {
                if (depths1[k] != 0) continue;
                auto rec = parseBitInt72RecordStmt(fn1.statements[k], k);
                if (!rec) continue;
                if (!localSlotByteOff.contains(rec->dstExpr)) continue;
                // Soundness: verify `rec->dstExpr` is NEVER used outside decl, k, and info.asmStmtIdx!
                bool singleUse = true;
                for (std::size_t j = 0; j < fn1.statements.size(); ++j) {
                    if (j == k || j == info.asmStmtIdx) continue;
                    if (fn1.statements[j].code.find(rec->dstExpr) == std::string::npos) continue;
                    const auto ls = splitLinesTrimmed(fn1.statements[j].code);
                    for (const auto ln : ls) {
                        if (ln.find(rec->dstExpr) == std::string_view::npos) continue;
                        if (ln != ("unsigned _BitInt(72) " + rec->dstExpr + "{};")) {
                            singleUse = false;
                            break;
                        }
                    }
                    if (!singleUse) break;
                }
                if (singleUse) {
                    localRecs[rec->dstExpr] = std::move(*rec);
                }
            }

            // Check cross-function frame pre-packing opportunity in sibling segment `fn0`!
            std::size_t f0Idx = SIZE_MAX;
            std::size_t frameBaseOff = 0;
            std::unordered_map<std::size_t, ParsedBitInt72Rec> f0FrameRecs;
            std::unordered_map<std::size_t, std::size_t> f0IdxToRelOff;
            bool canFuseCrossSegment = false;

            if (!mixedFramePrefix && !framePrefix.empty() && !frameIdxToByteOff.empty()) {
                // Verify `frameIdxToByteOff` maps bijectively onto contiguous byte window `[minOff, minOff + M*9)`.
                std::size_t minOff = SIZE_MAX, maxOff = 0;
                std::unordered_set<std::size_t> seenFrameIdx;
                bool uniqueIdx = true;
                for (const auto& [fi, bo] : frameIdxToByteOff) {
                    if (!seenFrameIdx.insert(fi).second) { uniqueIdx = false; break; }
                    minOff = std::min(minOff, bo);
                    maxOff = std::max(maxOff, bo);
                }
                const std::size_t M = frameIdxToByteOff.size();
                if (uniqueIdx && maxOff == minOff + (M - 1U) * 9U) {
                    // Locate sibling segment function `<base>_segment_*` writing `framePrefix`!
                    const auto segPos = fn1.name.rfind("_segment_");
                    if (segPos != std::string::npos) {
                        const std::string baseName = fn1.name.substr(0, segPos);
                        const std::string segPfx = baseName + "_segment_";
                        // Verify NO other function in the same node group touches `framePrefix` except `fn0` and `fn1`!
                        std::size_t writerFn = SIZE_MAX;
                        bool cleanGroup = true;
                        for (std::size_t fi = 0; fi < functions.size(); ++fi) {
                            if (fi == f1Idx) continue;
                            const auto& fn = functions[fi];
                            if (!(fn.name == baseName || fn.name.starts_with(segPfx))) continue;
                            bool mentions = false;
                            for (const auto& st : fn.statements) {
                                if (st.code.find(framePrefix) != std::string::npos) {
                                    mentions = true;
                                    break;
                                }
                            }
                            if (mentions) {
                                if (writerFn == SIZE_MAX) writerFn = fi;
                                else { cleanGroup = false; break; }
                            }
                        }
                        // Also verify `fn1` itself has ZERO mentions of `framePrefix` outside `info.asmStmtIdx`!
                        if (cleanGroup && writerFn != SIZE_MAX) {
                            for (std::size_t k = 0; k < fn1.statements.size(); ++k) {
                                if (k == info.asmStmtIdx) continue;
                                if (fn1.statements[k].code.find(framePrefix) != std::string::npos) {
                                    cleanGroup = false;
                                    break;
                                }
                            }
                        }
                        if (cleanGroup && writerFn != SIZE_MAX) {
                            auto& fn0 = functions[writerFn];
                            const auto depths0 = computeBraceDepths(fn0.statements);
                            bool f0AllMatched = true;
                            for (std::size_t k = 0; k < fn0.statements.size(); ++k) {
                                if (fn0.statements[k].code.find(framePrefix) == std::string::npos) continue;
                                if (depths0[k] != 0) { f0AllMatched = false; break; }
                                auto rec = parseBitInt72RecordStmt(fn0.statements[k], k);
                                if (!rec) { f0AllMatched = false; break; }
                                auto fr = parseP13ArrayRef(rec->dstExpr, /*allowFrame=*/true, /*allow2D=*/false);
                                if (!fr || fr->prefix != framePrefix || !seenFrameIdx.contains(fr->index) ||
                                    f0FrameRecs.contains(fr->index)) {
                                    f0AllMatched = false;
                                    break;
                                }
                                f0FrameRecs[fr->index] = std::move(*rec);
                            }
                            if (f0AllMatched && f0FrameRecs.size() == M) {
                                f0Idx = writerFn;
                                frameBaseOff = minOff;
                                for (const auto& [fi, bo] : frameIdxToByteOff) {
                                    f0IdxToRelOff[fi] = bo - frameBaseOff;
                                }
                                canFuseCrossSegment = true;
                            }
                        }
                    }
                }
            }

            // Rewrite `fn0` if cross-segment pre-packing is certified!
            if (canFuseCrossSegment) {
                auto& fn0 = functions[f0Idx];
                const std::size_t M = frameIdxToByteOff.size();
                const std::string bufPtr = "reinterpret_cast<std::uint8_t*>(" + framePrefix + ")";
                const std::string guard = "if constexpr (std::endian::native == std::endian::little && sizeof(" +
                                          framePrefix + ") >= " + std::to_string(M * 9U) + "U) {\n";
                for (const auto& [fi, rec] : f0FrameRecs) {
                    const std::size_t relOff = f0IdxToRelOff[fi];
                    std::string orig = fn0.statements[rec.stmtIdx].code;
                    std::string rep = guard + emitDirectPack72Rec9(bufPtr, relOff, rec.fields) +
                                      "} else {\n" + orig + "\n}\n";
                    fn0.statements[rec.stmtIdx].code = std::move(rep);
                }
                ++stats.functionsTouched;
            }

            // Now rewrite `fn1`:
            // 1. Hoist `std::array<std::uint32_t, W> <argVar>{};` + `grh_ps_p72_dst_<id>` before the earliest
            //    rewritten local `_BitInt(72)` record (or at `info.asmStmtIdx` if none).
            const std::size_t id = uid++;
            const std::string dstPtrName = "grh_ps_p72_dst_" + std::to_string(id);
            std::size_t hoistIdx = info.asmStmtIdx;
            for (const auto& [v, rec] : localRecs) {
                hoistIdx = std::min(hoistIdx, rec.stmtIdx);
            }

            // Rewrite each local `_BitInt(72)` record to write 9 bytes directly into `dstPtrName + byteOff`!
            std::unordered_set<std::string> deadVars;
            deadVars.insert(info.tmpVar);
            for (const auto& [v, rec] : localRecs) {
                const std::size_t bo = localSlotByteOff[v];
                fn1.statements[rec.stmtIdx].code = emitDirectPack72Rec9(dstPtrName, bo, rec.fields);
                deadVars.insert(v);
            }

            // Prepend `std::array<std::uint32_t, W> <argVar>{};` + `dstPtrName` at `hoistIdx`!
            const std::string hoistHdr =
                "std::array<std::uint32_t, " + std::to_string(info.argWords) + "> " + info.argVar + "{};\n" +
                "auto* const " + dstPtrName + " = reinterpret_cast<std::uint8_t*>(" + info.argVar + ".data());\n";

            // Build replacement for `info.asmStmtIdx`: copy any remaining non-rewritten slots directly into `dstPtrName`!
            std::string asmRep;
            asmRep.reserve(1024);
            auto emitBitInt72Copy = [&](const std::string& expr, std::size_t bo, const char* indent) {
                asmRep += std::string(indent) + "{ const unsigned _BitInt(72) grh_v = static_cast<unsigned _BitInt(72)>(" +
                          expr + "); if constexpr (std::endian::native == std::endian::little) { __builtin_memcpy(" +
                          dstPtrName + " + " + std::to_string(bo) +
                          "U, &grh_v, 9U); } else { for (unsigned grh_b = 0U; grh_b < 9U; ++grh_b) " +
                          dstPtrName + "[" + std::to_string(bo) +
                          "U + grh_b] = static_cast<std::uint8_t>(grh_v >> (grh_b * 8U)); } }\n";
            };
            if (canFuseCrossSegment) {
                const std::size_t M = frameIdxToByteOff.size();
                asmRep += "if constexpr (std::endian::native == std::endian::little && sizeof(" +
                          framePrefix + ") >= " + std::to_string(M * 9U) + "U) {\n";
                asmRep += "    __builtin_memcpy(" + dstPtrName + " + " + std::to_string(frameBaseOff) +
                          "U, reinterpret_cast<const std::uint8_t*>(" + framePrefix + "), " +
                          std::to_string(M * 9U) + "U);\n";
                asmRep += "} else {\n";
                for (const auto& [fi, bo] : frameIdxToByteOff) {
                    emitBitInt72Copy(framePrefix + "[" + std::to_string(fi) + "]", bo, "    ");
                }
                asmRep += "}\n";
            } else {
                for (const auto& [fi, bo] : frameIdxToByteOff) {
                    emitBitInt72Copy(framePrefix + "[" + std::to_string(fi) + "]", bo, "");
                }
            }
            for (const auto& sl : info.slots) {
                if (isValidIdentSv(sl.srcExpr) && !localRecs.contains(sl.srcExpr)) {
                    emitBitInt72Copy(sl.srcExpr, sl.byteOff, "");
                }
            }
            for (const auto& sl : otherSlots) {
                emitBitInt72Copy(sl.srcExpr, sl.byteOff, "");
            }

            if (hoistIdx == info.asmStmtIdx) {
                fn1.statements[info.asmStmtIdx].code = hoistHdr + asmRep;
            } else {
                fn1.statements[hoistIdx].code = hoistHdr + fn1.statements[hoistIdx].code;
                fn1.statements[info.asmStmtIdx].code = std::move(asmRep);
            }

            // Update `info.dpiStmtIdx`: remove duplicate `std::array<std::uint32_t, W> <argVar>{};` and `dpiPack<B>(...)`!
            {
                const std::string arrDeclLine =
                    "std::array<std::uint32_t, " + std::to_string(info.argWords) + "> " + info.argVar + "{};";
                const std::string packPfx = "grh_runtime::dpiPack<" + std::to_string(info.totalBits) + ">(" + info.argVar + ",";
                std::string newDpi;
                newDpi.reserve(fn1.statements[info.dpiStmtIdx].code.size());
                for (const auto ln : splitLinesTrimmed(fn1.statements[info.dpiStmtIdx].code)) {
                    if (ln == arrDeclLine || ln.starts_with(packPfx)) continue;
                    newDpi.append(ln);
                    newDpi.push_back('\n');
                }
                fn1.statements[info.dpiStmtIdx].code = std::move(newDpi);
            }

            sweepDeadBitIntDecls(fn1.statements, deadVars);
            ++stats.p13Pack72Tables;
            stats.p13Pack72Records += info.numRecords;
            ++stats.functionsTouched;
            anyChanged = true;
            break; // one Pack72 table per consumer function
        }
    }
    return anyChanged;
}

// Eliminate avoidable Pack56 intermediate `_BitInt(B)` buffer + `dpiPack<B>` copy:
//   `<tmpVar> = 0; grh_progsynth_pack56_table(..., reinterpret_cast<std::uint8_t*>(&<tmpVar>));`
//   followed immediately by `dpiPack<B>(<argVar>, <tmpVar>);` -> pack directly into `<argVar>.data()`!
inline bool runPack56DirectDpiElimPass(std::vector<emit::ModelStatement>& stmts,
                                       ArrayLoopOptStats& stats) {
    if (!core::generationFlag("progsynth-p13-pack72", true)) return false;

    bool anyChanged = false;
    std::unordered_set<std::string> deadVars;
    const auto depths = computeBraceDepths(stmts);
    for (std::size_t i = 0; i + 1 < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        const auto& c0 = stmts[i].code;
        if (c0.find("grh_progsynth_pack56_table(") == std::string::npos) continue;

        const std::string_view marker = "reinterpret_cast<std::uint8_t*>(&";
        const auto mp = c0.find(marker);
        if (mp == std::string::npos) continue;
        const auto rp = c0.find("));", mp + marker.size());
        if (rp == std::string::npos) continue;
        const std::string tmpVar(trimSv(std::string_view(c0).substr(mp + marker.size(), rp - mp - marker.size())));
        if (!isValidIdentSv(tmpVar)) continue;

        std::size_t j = i + 1;
        while (j < stmts.size() && stmts[j].code.empty()) ++j;
        if (j >= stmts.size() || depths[j] != 0) continue;
        const auto& c1 = stmts[j].code;
        if (c1.find("grh_runtime::dpiPack<") == std::string::npos || c1.find(tmpVar) == std::string::npos)
            continue;

        // Verify `tmpVar` is ONLY used in its decl, stmts[i], and stmts[j]!
        bool cleanTmp = true;
        for (std::size_t k = 0; k < stmts.size(); ++k) {
            if (k == i || k == j) continue;
            if (stmts[k].code.find(tmpVar) == std::string::npos) continue;
            for (const auto ln : splitLinesTrimmed(stmts[k].code)) {
                if (ln.find(tmpVar) == std::string_view::npos) continue;
                if (!(ln.starts_with("unsigned _BitInt(") && ln.ends_with(") " + tmpVar + "{};"))) {
                    cleanTmp = false;
                    break;
                }
            }
            if (!cleanTmp) break;
        }
        if (!cleanTmp) continue;

        // Parse `grh_runtime::dpiPack<Bits>(<argVar>, <tmpVar>);` and `std::array<std::uint32_t, W> <argVar>{};`
        std::string argVar;
        std::size_t bits = 0;
        std::size_t words = 0;
        const auto lines1 = splitLinesTrimmed(c1);
        std::size_t packLine = SIZE_MAX;
        for (std::size_t l = 0; l < lines1.size(); ++l) {
            auto ln = lines1[l];
            if (!ln.starts_with("grh_runtime::dpiPack<") || !ln.ends_with(");")) continue;
            const auto gt = ln.find(">(");
            const auto comma = ln.find(", ", gt);
            if (gt == std::string_view::npos || comma == std::string_view::npos) continue;
            const auto bOpt = parseUintLit(ln.substr(21, gt - 21));
            const auto av = trimSv(ln.substr(gt + 2, comma - gt - 2));
            const auto val = unwrapStaticCast(ln.substr(comma + 2, ln.size() - comma - 4));
            if (bOpt && isValidIdentSv(av) && val == tmpVar) {
                bits = static_cast<std::size_t>(*bOpt);
                argVar = std::string(av);
                packLine = l;
                break;
            }
        }
        if (packLine == SIZE_MAX || argVar.empty()) continue;

        const std::string arrEnd = "> " + argVar + "{};";
        for (const auto ln : lines1) {
            if (ln.starts_with("std::array<std::uint32_t, ") && ln.ends_with(arrEnd)) {
                if (auto wOpt = parseUintLit(ln.substr(26, ln.size() - 26 - arrEnd.size()))) {
                    words = static_cast<std::size_t>(*wOpt);
                    break;
                }
            }
        }
        const std::size_t bytes = (bits + 7U) / 8U;
        if (words * 4U < bytes || words * 4U >= bytes + 4U) continue;

        // Rewrite `stmts[i]` to declare `argVar{}` and pack directly into `argVar.data()`!
        // Remove `<tmpVar> = 0;` and replace `&<tmpVar>` with `<argVar>.data()`!
        std::string newPack;
        newPack.reserve(c0.size() + 128);
        newPack += "std::array<std::uint32_t, " + std::to_string(words) + "> " + argVar + "{};\n";
        const std::string zeroLine = tmpVar + " = 0;";
        const std::string oldTarget = "reinterpret_cast<std::uint8_t*>(&" + tmpVar + ")";
        const std::string newTarget = "reinterpret_cast<std::uint8_t*>(" + argVar + ".data())";
        for (const auto ln : splitLinesTrimmed(c0)) {
            if (ln == zeroLine) continue;
            std::string s(ln);
            if (const auto p = s.find(oldTarget); p != std::string::npos) {
                s.replace(p, oldTarget.size(), newTarget);
            }
            newPack += s;
            newPack.push_back('\n');
        }
        stmts[i].code = std::move(newPack);

        // Remove duplicate `std::array<std::uint32_t, W> <argVar>{};` and `dpiPack<Bits>(...)` from `stmts[j]`!
        const std::string arrDeclLine = "std::array<std::uint32_t, " + std::to_string(words) + "> " + argVar + "{};";
        std::string newDpi;
        newDpi.reserve(c1.size());
        for (std::size_t l = 0; l < lines1.size(); ++l) {
            if (l == packLine || lines1[l] == arrDeclLine) continue;
            newDpi.append(lines1[l]);
            newDpi.push_back('\n');
        }
        stmts[j].code = std::move(newDpi);
        deadVars.insert(tmpVar);
        ++stats.p13Pack56DirectDpi;
        anyChanged = true;
    }
    if (anyChanged) {
        sweepDeadBitIntDecls(stmts, deadVars);
    }
    return anyChanged;
}

// =============================================================================
// ENGINE 2 (P13E-3a): Decode Multi-Mask Arbitrary-Bit-Offset AVX2 Unpack
//   Matches runs of >= 8 contiguous 1-bit publish blocks extracting arbitrary
//   bits `b_k` from a shared `srcVar` (`uint32_t`/`uint64_t`) into `dst[base+k]`
//   with heterogeneous `active_mask_*` / `grh_chg_*` / `grh_value_changed_*` /
//   `Sync::orByte` updates.
//   Strictly preserves exact `next ^ old` vs `next != old` over ALL 0..255 bytes!
// =============================================================================

struct UnpackEffect {
    enum class Kind {
        ActiveMask64,  // `<var> |= scalarActivityMask(change_mask & <mask64>);`
        ActiveMask8,   // `<var> |= change_bit;` or `static_cast<uint8_t>(change_bit << S)` or `(-change_bit) & M`
        ValueChanged,  // `<var> |= change_mask != 0;`
        ChgVar,        // `<var> |= static_cast<uint8_t>(next != dst);` or `change_bit`
        SyncOrByte,    // `<prefix>::orByte(<target>, <argExpr>);`
    };
    Kind kind;
    std::string target;      // variable name OR `<prefix>::orByte(<arr[idx]>`
    std::string syncPrefix;  // for SyncOrByte
    std::string syncTarget;  // for SyncOrByte
    std::uint64_t mask = 0;  // 64-bit mask (ActiveMask64) or 8-bit mask (ActiveMask8 / SyncOrByte)
    std::uint8_t shift = 0;  // for `change_bit << shift` (needed for exact non-canonical fallback!)
    bool isNegMask = false;  // true if `(-change_bit) & mask`
    bool isRawShift = false; // true if `change_bit << shift` (shift == 0 means raw `change_bit`)
};

struct UnpackLane {
    std::size_t stmtIdx = 0;
    std::string srcVar;
    unsigned bitIdx = 0; // 0..63
    std::string dstPrefix;
    std::size_t dstIndex = 0;
    bool usesXorChangeBit = false; // true if `change_bit = next ^ dst`, false if `next != dst`
    std::vector<UnpackEffect> effects;
};

inline bool parseChangeBitByteExpr(std::string_view expr, std::uint8_t& outMask,
                                   std::uint8_t& outShift, bool& outIsNegMask, bool& outIsRawShift) {
    expr = trimSv(expr);
    outMask = 0;
    outShift = 0;
    outIsNegMask = false;
    outIsRawShift = false;
    if (expr == "change_bit") {
        outMask = 1U;
        outShift = 0U;
        outIsRawShift = true;
        return true;
    }
    constexpr std::string_view kShPfx = "static_cast<std::uint8_t>(change_bit << ";
    if (expr.starts_with(kShPfx) && expr.ends_with(")")) {
        const auto sOpt = parseUintLit(expr.substr(kShPfx.size(), expr.size() - kShPfx.size() - 1));
        if (!sOpt || *sOpt >= 8ULL) return false;
        outShift = static_cast<std::uint8_t>(*sOpt);
        outMask = static_cast<std::uint8_t>(1U << outShift);
        outIsRawShift = true;
        return true;
    }
    constexpr std::string_view kNegPfx = "static_cast<std::uint8_t>(-change_bit) & ";
    if (expr.starts_with(kNegPfx)) {
        const auto mOpt = parseUintLit(expr.substr(kNegPfx.size()));
        if (!mOpt || *mOpt > 255ULL) return false;
        outMask = static_cast<std::uint8_t>(*mOpt);
        outIsNegMask = true;
        return true;
    }
    return false;
}

inline std::optional<UnpackLane> parseUnpackLaneStmt(const emit::ModelStatement& st,
                                                     std::size_t stmtIdx) {
    if (st.code.find("auto next = static_cast<std::uint8_t>(") == std::string::npos ||
        st.code.find("& 0x1ULL") == std::string::npos)
        return std::nullopt;

    const auto lines = extractInnerLines(st.code);
    if (lines.size() < 3) return std::nullopt;

    // L0: `auto next = static_cast<std::uint8_t>((((<srcVar> >> <bit>)) & 0x1ULL));`
    //  or `auto next = static_cast<std::uint8_t>(((<srcVar>) & 0x1ULL));`
    auto l0 = lines[0];
    constexpr std::string_view kNextPfx = "auto next = static_cast<std::uint8_t>(";
    if (!l0.starts_with(kNextPfx) || !l0.ends_with(");")) return std::nullopt;
    auto rhs0 = stripOuterParens(l0.substr(kNextPfx.size(), l0.size() - kNextPfx.size() - 2));
    const auto amp = rhs0.rfind(" & ");
    if (amp == std::string_view::npos) return std::nullopt;
    const auto m0 = parseUintLit(stripOuterParens(rhs0.substr(amp + 3)));
    if (!m0 || *m0 != 1ULL) return std::nullopt;
    auto shPart = stripOuterParens(rhs0.substr(0, amp));
    std::string srcVar;
    unsigned bitIdx = 0;
    if (const auto shr = shPart.rfind(" >> "); shr != std::string_view::npos) {
        const auto sv = stripOuterParens(shPart.substr(0, shr));
        const auto bOpt = parseUintLit(stripOuterParens(shPart.substr(shr + 4)));
        if (!isValidIdentSv(sv) || !bOpt || *bOpt >= 64ULL) return std::nullopt;
        srcVar = std::string(sv);
        bitIdx = static_cast<unsigned>(*bOpt);
    } else if (isValidIdentSv(shPart)) {
        srcVar = std::string(shPart);
        bitIdx = 0U;
    } else {
        return std::nullopt;
    }

    // Form A (compact `grh_chg_*` 3-line block):
    //   L1: `<chgVar> |= static_cast<std::uint8_t>(next != <dst>);`
    //   L2: `<dst> = next;`
    if (lines.size() == 3 && lines[2].ends_with(" = next;")) {
        const auto dstSv = trimSv(lines[2].substr(0, lines[2].size() - 8));
        auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/false);
        if (!dstRef) return std::nullopt;
        const std::string expectTail = " |= static_cast<std::uint8_t>(next != " + std::string(dstSv) + ");";
        if (!lines[1].ends_with(expectTail)) return std::nullopt;
        const auto chgVar = trimSv(lines[1].substr(0, lines[1].size() - expectTail.size()));
        if (!isValidIdentSv(chgVar)) return std::nullopt;
        UnpackLane lane{stmtIdx, std::move(srcVar), bitIdx, std::move(dstRef->prefix), dstRef->index, false, {}};
        lane.effects.push_back(UnpackEffect{UnpackEffect::Kind::ChgVar, std::string(chgVar), {}, {}, 1ULL, 0, false, false});
        return lane;
    }

    // Form B (standard multi-mask publish block):
    //   L1: `const std::uint8_t change_bit = static_cast<std::uint8_t>(next ^ <dst>);` (or `!=`)
    //   L2: `const auto change_mask = -static_cast<std::uint64_t>(change_bit);` (optional!)
    //   L_store: `<dst> = next;`
    //   L_eff...: strict whitelist of mask/sync updates!
    if (lines.size() < 4) return std::nullopt;
    bool usesXor = false;
    std::string dstSv;
    {
        auto l1 = lines[1];
        constexpr std::string_view kCbXor = "const std::uint8_t change_bit = static_cast<std::uint8_t>(next ^ ";
        constexpr std::string_view kCbNe  = "const std::uint8_t change_bit = static_cast<std::uint8_t>(next != ";
        if (l1.starts_with(kCbXor) && l1.ends_with(");")) {
            usesXor = true;
            dstSv = std::string(trimSv(l1.substr(kCbXor.size(), l1.size() - kCbXor.size() - 2)));
        } else if (l1.starts_with(kCbNe) && l1.ends_with(");")) {
            usesXor = false;
            dstSv = std::string(trimSv(l1.substr(kCbNe.size(), l1.size() - kCbNe.size() - 2)));
        } else {
            return std::nullopt;
        }
    }
    auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/false);
    if (!dstRef) return std::nullopt;

    std::size_t idx = 2;
    if (idx < lines.size() && lines[idx] == "const auto change_mask = -static_cast<std::uint64_t>(change_bit);") {
        ++idx;
    }
    if (idx >= lines.size() || lines[idx] != (dstSv + " = next;")) return std::nullopt;
    ++idx;

    UnpackLane lane{stmtIdx, std::move(srcVar), bitIdx, std::move(dstRef->prefix), dstRef->index, usesXor, {}};
    for (; idx < lines.size(); ++idx) {
        auto ln = lines[idx];
        if (!ln.ends_with(";")) return std::nullopt;
        ln.remove_suffix(1);

        // 1. `<am64> |= scalarActivityMask(change_mask & <M>);`
        if (const auto pos = ln.find(" |= scalarActivityMask(change_mask & "); pos != std::string_view::npos) {
            if (!ln.ends_with(")")) return std::nullopt;
            const auto var = trimSv(ln.substr(0, pos));
            const auto mOpt = parseUintLit(ln.substr(pos + 37, ln.size() - pos - 38));
            if (!isValidIdentSv(var) || !mOpt) return std::nullopt;
            lane.effects.push_back(UnpackEffect{UnpackEffect::Kind::ActiveMask64, std::string(var), {}, {}, *mOpt, 0, true, false});
            continue;
        }
        // 2. `<vc> |= change_mask != 0;`
        if (const auto pos = ln.find(" |= change_mask != 0"); pos != std::string_view::npos && pos + 20 == ln.size()) {
            const auto var = trimSv(ln.substr(0, pos));
            if (!isValidIdentSv(var)) return std::nullopt;
            lane.effects.push_back(UnpackEffect{UnpackEffect::Kind::ValueChanged, std::string(var), {}, {}, 1ULL, 0, false, false});
            continue;
        }
        // 3. `<prefix>::orByte(<arr[idx]>, <argExpr>)`
        if (const auto orPos = ln.find("::orByte("); orPos != std::string_view::npos && ln.ends_with(")")) {
            const auto syncPfx = trimSv(ln.substr(0, orPos));
            if (syncPfx != "Sync" && syncPfx != "grh_runtime::Sync<false>" && syncPfx != "grh_runtime::Sync<true>")
                return std::nullopt;
            const auto inner = ln.substr(orPos + 9, ln.size() - orPos - 10);
            const auto comma = inner.find(", ");
            if (comma == std::string_view::npos) return std::nullopt;
            const auto syncTgt = trimSv(inner.substr(0, comma));
            const auto argExpr = trimSv(inner.substr(comma + 2));
            std::uint8_t m8 = 0, sh = 0;
            bool isNeg = false, isRaw = false;
            if (!parseChangeBitByteExpr(argExpr, m8, sh, isNeg, isRaw)) return std::nullopt;
            lane.effects.push_back(UnpackEffect{
                UnpackEffect::Kind::SyncOrByte,
                std::string(syncPfx) + "::orByte(" + std::string(syncTgt) + ")",
                std::string(syncPfx), std::string(syncTgt),
                m8, sh, isNeg, isRaw});
            continue;
        }
        // 4. `<am8> |= <change_bit byte expr>`
        if (const auto pos = ln.find(" |= "); pos != std::string_view::npos) {
            const auto var = trimSv(ln.substr(0, pos));
            const auto rhs = trimSv(ln.substr(pos + 4));
            if (!isValidIdentSv(var)) return std::nullopt;
            std::uint8_t m8 = 0, sh = 0;
            bool isNeg = false, isRaw = false;
            if (!parseChangeBitByteExpr(rhs, m8, sh, isNeg, isRaw)) return std::nullopt;
            lane.effects.push_back(UnpackEffect{
                UnpackEffect::Kind::ActiveMask8, std::string(var), {}, {}, m8, sh, isNeg, isRaw});
            continue;
        }
        return std::nullopt; // unknown statement -> reject cleanly!
    }
    return lane;
}

inline bool runDecodeMultiMaskUnpackPass(std::vector<emit::ModelStatement>& stmts,
                                         ArrayLoopOptStats& stats,
                                         std::size_t& uid) {
    if (!core::generationFlag("progsynth-p13-unpack", true)) return false;

    const auto depths = computeBraceDepths(stmts);
    bool anyChanged = false;
    std::size_t i = 0;
    while (i < stmts.size()) {
        if (depths[i] != 0) { ++i; continue; }
        auto first = parseUnpackLaneStmt(stmts[i], i);
        if (!first) { ++i; continue; }

        std::vector<UnpackLane> run;
        run.push_back(std::move(*first));
        std::size_t j = i + 1;
        while (j < stmts.size()) {
            if (stmts[j].code.empty()) { ++j; continue; }
            if (depths[j] != 0) break;
            auto nxt = parseUnpackLaneStmt(stmts[j], j);
            if (!nxt) break;
            const auto& prev = run.back();
            if (nxt->srcVar != prev.srcVar ||
                nxt->dstPrefix != prev.dstPrefix ||
                nxt->dstIndex != prev.dstIndex + 1U)
                break;
            run.push_back(std::move(*nxt));
            ++j;
        }

        if (run.size() < 8U) {
            i = run.back().stmtIdx + 1;
            continue;
        }

        // Emit chunked 16-byte / 32-byte pure-VEX AVX2/SSE unpack kernels (0 EVEX, 0 %zmm)!
        const std::size_t firstPos = run.front().stmtIdx;
        const std::size_t lastPos = run.back().stmtIdx;
        std::string out;
        out.reserve(2048 + run.size() * 96);
        out += "{\n";
        out += "const std::uint64_t grh_ps_u_src = static_cast<std::uint64_t>(" + run.front().srcVar + ");\n";
        out += "auto* const grh_ps_u_dst = &" + run.front().dstPrefix + "[" + std::to_string(run.front().dstIndex) + "];\n";

        std::size_t off = 0;
        while (off < run.size()) {
            const std::size_t rem = run.size() - off;
            const std::size_t chunkW = (rem >= 32U) ? 32U : (rem >= 17U ? rem : (rem >= 16U ? 16U : rem));
            const bool use32 = (chunkW > 16U);
            const std::size_t vecW = use32 ? 32U : 16U;
            const std::uint32_t laneMask = (chunkW == 32U) ? 0xFFFFFFFFU : ((1U << chunkW) - 1U);
            const std::size_t cid = uid++;

            // Check whether ANY lane in this chunk uses `next ^ old` in a non-boolean-only way
            bool needNonCanonGuard = false;
            for (std::size_t k = 0; k < chunkW; ++k) {
                const auto& ln = run[off + k];
                if (!ln.usesXorChangeBit) continue;
                for (const auto& ef : ln.effects) {
                    if (ef.kind != UnpackEffect::Kind::ValueChanged && ef.kind != UnpackEffect::Kind::ChgVar) {
                        needNonCanonGuard = true;
                        break;
                    }
                }
                if (needNonCanonGuard) break;
            }

            out += "{\n";
            out += "using V = std::uint8_t __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            out += "using S = char __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            out += "const V vz{};\n";
            // Build shuf + bitm tables for arbitrary non-monotonic bit offsets!
            out += "alignas(" + std::to_string(vecW) + ") const std::uint8_t shuf_a[" + std::to_string(vecW) + "] = {";
            for (std::size_t k = 0; k < vecW; ++k) {
                if (k) out += ",";
                out += (k < chunkW) ? std::to_string(run[off + k].bitIdx >> 3U) : "0";
            }
            out += "};\n";
            out += "alignas(" + std::to_string(vecW) + ") const std::uint8_t bitm_a[" + std::to_string(vecW) + "] = {";
            for (std::size_t k = 0; k < vecW; ++k) {
                if (k) out += ",";
                out += (k < chunkW) ? std::to_string(1U << (run[off + k].bitIdx & 7U)) : "0";
            }
            out += "};\n";

            // Extract `vn` (exact 0/1 per lane, 0 in padding lanes chunkW..vecW-1!)
            if (use32) {
                out += "#if defined(__AVX2__)\n";
                out += "std::uint64_t src_rep[4] = {grh_ps_u_src, grh_ps_u_src, grh_ps_u_src, grh_ps_u_src};\n";
                out += "S vsrc, vshuf;\n";
                out += "__builtin_memcpy(&vsrc, src_rep, 32U);\n";
                out += "__builtin_memcpy(&vshuf, shuf_a, 32U);\n";
                out += "V vbitm;\n";
                out += "__builtin_memcpy(&vbitm, bitm_a, 32U);\n";
                out += "const V vb = __builtin_bit_cast(V, __builtin_ia32_pshufb256(vsrc, vshuf));\n";
                out += "const V vn = __builtin_bit_cast(V, (vb & vbitm) != vz) & static_cast<std::uint8_t>(1U);\n";
                out += "#else\n";
            } else {
                out += "#if defined(__SSSE3__)\n";
                out += "std::uint64_t src_rep[2] = {grh_ps_u_src, grh_ps_u_src};\n";
                out += "S vsrc, vshuf;\n";
                out += "__builtin_memcpy(&vsrc, src_rep, 16U);\n";
                out += "__builtin_memcpy(&vshuf, shuf_a, 16U);\n";
                out += "V vbitm;\n";
                out += "__builtin_memcpy(&vbitm, bitm_a, 16U);\n";
                out += "const V vb = __builtin_bit_cast(V, __builtin_ia32_pshufb128(vsrc, vshuf));\n";
                out += "const V vn = __builtin_bit_cast(V, (vb & vbitm) != vz) & static_cast<std::uint8_t>(1U);\n";
                out += "#else\n";
            }
            out += "std::uint8_t vn_a[" + std::to_string(vecW) + "]{};\n";
            out += "for (std::size_t q = 0; q < " + std::to_string(chunkW) + "U; ++q) "
                   "vn_a[q] = static_cast<std::uint8_t>((((grh_ps_u_src >> (shuf_a[q] * 8U)) & bitm_a[q]) != 0ULL));\n";
            out += "V vn; __builtin_memcpy(&vn, vn_a, " + std::to_string(vecW) + "U);\n";
            out += "#endif\n";

            // Load `vo` (padded with 0 for partial chunks), store `vn`, compute exact `dm_ne = ~pmovmskb(cmpeq(vo, vn)) & laneMask`!
            out += "V vo{};\n";
            out += "__builtin_memcpy(&vo, grh_ps_u_dst + " + std::to_string(off) + "U, " + std::to_string(chunkW) + "U);\n";
            out += "__builtin_memcpy(grh_ps_u_dst + " + std::to_string(off) + "U, &vn, " + std::to_string(chunkW) + "U);\n";
            if (use32) {
                out += "#if defined(__AVX2__)\n";
                out += "const std::uint32_t dm_eq_" + std::to_string(cid) +
                       " = static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256(__builtin_bit_cast(S, static_cast<V>(vo == vn))));\n";
                out += "const std::uint32_t dm_" + std::to_string(cid) + " = (~dm_eq_" + std::to_string(cid) +
                       ") & " + std::to_string(laneMask) + "U;\n";
                out += "#else\n";
            } else {
                out += "#if defined(__SSE2__)\n";
                out += "const std::uint32_t dm_eq_" + std::to_string(cid) +
                       " = static_cast<std::uint32_t>(__builtin_ia32_pmovmskb128(__builtin_bit_cast(S, static_cast<V>(vo == vn))));\n";
                out += "const std::uint32_t dm_" + std::to_string(cid) + " = (~dm_eq_" + std::to_string(cid) +
                       ") & " + std::to_string(laneMask) + "U;\n";
                out += "#else\n";
            }
            out += "std::uint32_t dm_" + std::to_string(cid) + " = 0U;\n";
            out += "for (std::size_t q = 0; q < " + std::to_string(chunkW) + "U; ++q) "
                   "dm_" + std::to_string(cid) + " |= (static_cast<std::uint32_t>(vo[q] != vn[q]) << q);\n";
            out += "#endif\n";

            // Collect grouped coalesced updates for the fast canonical path!
            // Group 64-bit active masks by (var, mask64) -> trigMask!
            std::map<std::pair<std::string, std::uint64_t>, std::uint32_t> grpAm64;
            // Group 8-bit active masks by (var, mask8) -> trigMask!
            std::map<std::pair<std::string, std::uint8_t>, std::uint32_t> grpAm8;
            // Group valueChanged / chgVar by var -> trigMask!
            std::map<std::string, std::uint32_t> grpVc;
            std::map<std::string, std::uint32_t> grpChg;
            // Group Sync::orByte by (syncPrefix, syncTarget, mask8) -> trigMask!
            std::map<std::tuple<std::string, std::string, std::uint8_t>, std::uint32_t> grpSync;

            for (std::size_t k = 0; k < chunkW; ++k) {
                const std::uint32_t bit = (1U << k);
                for (const auto& ef : run[off + k].effects) {
                    switch (ef.kind) {
                    case UnpackEffect::Kind::ActiveMask64:
                        grpAm64[{ef.target, ef.mask}] |= bit;
                        break;
                    case UnpackEffect::Kind::ActiveMask8:
                        grpAm8[{ef.target, static_cast<std::uint8_t>(ef.mask)}] |= bit;
                        break;
                    case UnpackEffect::Kind::ValueChanged:
                        grpVc[ef.target] |= bit;
                        break;
                    case UnpackEffect::Kind::ChgVar:
                        grpChg[ef.target] |= bit;
                        break;
                    case UnpackEffect::Kind::SyncOrByte:
                        grpSync[{ef.syncPrefix, ef.syncTarget, static_cast<std::uint8_t>(ef.mask)}] |= bit;
                        break;
                    }
                }
            }

            const std::string dmVar = "dm_" + std::to_string(cid);
            out += "if (" + dmVar + " != 0U) {\n";

            auto emitGroupedFastPath = [&](std::string& dst) {
                for (const auto& [key, trig] : grpAm64) {
                    dst += key.first + " |= scalarActivityMask((-static_cast<std::uint64_t>((" + dmVar +
                           " & " + std::to_string(trig) + "U) != 0U)) & " + std::to_string(key.second) + "ULL);\n";
                }
                for (const auto& [key, trig] : grpAm8) {
                    dst += key.first + " |= static_cast<std::uint8_t>(-static_cast<std::uint8_t>((" + dmVar +
                           " & " + std::to_string(trig) + "U) != 0U)) & " + std::to_string(key.second) + "U;\n";
                }
                for (const auto& [var, trig] : grpVc) {
                    dst += var + " |= ((" + dmVar + " & " + std::to_string(trig) + "U) != 0U);\n";
                }
                for (const auto& [var, trig] : grpChg) {
                    dst += var + " |= static_cast<std::uint8_t>((" + dmVar + " & " + std::to_string(trig) + "U) != 0U);\n";
                }
                for (const auto& [key, trig] : grpSync) {
                    dst += std::get<0>(key) + "::orByte(" + std::get<1>(key) +
                           ", static_cast<std::uint8_t>(-static_cast<std::uint8_t>((" + dmVar +
                           " & " + std::to_string(trig) + "U) != 0U)) & " +
                           std::to_string(std::get<2>(key)) + "U);\n";
                }
            };

            if (needNonCanonGuard) {
                // Exact 0..255 soundness guard (`E3.2` + `NEG-3`):
                // Check if all old bytes in `vo` are canonical {0, 1} (`(vo & 0xFE) == 0`).
                // On real XiangShan 1-bit signals this is 100% taken; if an adversarial byte >= 2 appears,
                // fall back to exact bytewise `vo[k] ^ vn[k]` semantics!
                out += "const V vhi = vo & static_cast<std::uint8_t>(0xFEU);\n";
                if (use32) {
                    out += "#if defined(__AVX2__)\n";
                    out += "const std::uint32_t nc = (~static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256("
                           "__builtin_bit_cast(S, static_cast<V>(vhi == vz))))) & " + std::to_string(laneMask) + "U;\n";
                    out += "#else\n";
                } else {
                    out += "#if defined(__SSE2__)\n";
                    out += "const std::uint32_t nc = (~static_cast<std::uint32_t>(__builtin_ia32_pmovmskb128("
                           "__builtin_bit_cast(S, static_cast<V>(vhi == vz))))) & " + std::to_string(laneMask) + "U;\n";
                    out += "#else\n";
                }
                out += "std::uint32_t nc = 0U; for (std::size_t q = 0; q < " + std::to_string(chunkW) +
                       "U; ++q) nc |= (static_cast<std::uint32_t>(vhi[q] != 0U) << q);\n";
                out += "#endif\n";
                out += "if (__builtin_expect(nc == 0U, 1)) {\n";
                emitGroupedFastPath(out);
                out += "} else {\n";
                for (std::size_t k = 0; k < chunkW; ++k) {
                    const auto& ln = run[off + k];
                    out += "{ const std::uint8_t cb = " +
                           (ln.usesXorChangeBit ? ("static_cast<std::uint8_t>(vn[" + std::to_string(k) + "] ^ vo[" + std::to_string(k) + "])")
                                                : ("static_cast<std::uint8_t>(vn[" + std::to_string(k) + "] != vo[" + std::to_string(k) + "])")) +
                           "; const auto cm = -static_cast<std::uint64_t>(cb);\n";
                    for (const auto& ef : ln.effects) {
                        switch (ef.kind) {
                        case UnpackEffect::Kind::ActiveMask64:
                            out += ef.target + " |= scalarActivityMask(cm & " + std::to_string(ef.mask) + "ULL);\n";
                            break;
                        case UnpackEffect::Kind::ActiveMask8:
                            if (ef.isNegMask) {
                                out += ef.target + " |= static_cast<std::uint8_t>(-cb) & " + std::to_string(ef.mask) + "U;\n";
                            } else if (ef.shift == 0) {
                                out += ef.target + " |= cb;\n";
                            } else {
                                out += ef.target + " |= static_cast<std::uint8_t>(cb << " + std::to_string(ef.shift) + "U);\n";
                            }
                            break;
                        case UnpackEffect::Kind::ValueChanged:
                            out += ef.target + " |= (cm != 0ULL);\n";
                            break;
                        case UnpackEffect::Kind::ChgVar:
                            out += ef.target + " |= static_cast<std::uint8_t>(vn[" + std::to_string(k) + "] != vo[" + std::to_string(k) + "]);\n";
                            break;
                        case UnpackEffect::Kind::SyncOrByte:
                            if (ef.isNegMask) {
                                out += ef.syncPrefix + "::orByte(" + ef.syncTarget + ", static_cast<std::uint8_t>(-cb) & " + std::to_string(ef.mask) + "U);\n";
                            } else if (ef.shift == 0) {
                                out += ef.syncPrefix + "::orByte(" + ef.syncTarget + ", cb);\n";
                            } else {
                                out += ef.syncPrefix + "::orByte(" + ef.syncTarget + ", static_cast<std::uint8_t>(cb << " + std::to_string(ef.shift) + "U));\n";
                            }
                            break;
                        }
                    }
                    out += "}\n";
                }
                out += "}\n";
            } else {
                emitGroupedFastPath(out);
            }
            out += "}\n}\n";
            off += chunkW;
        }
        out += "}\n";

        auto merged = mergeStmtOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(out), std::move(merged));
        for (std::size_t k = firstPos + 1; k <= lastPos; ++k) {
            stmts[k].code.clear();
            stmts[k].origin.reset();
        }
        ++stats.p13DecodeUnpackRuns;
        stats.p13DecodeUnpackLanes += run.size();
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// ENGINE 3 (P13E-2): Byte-SIMD Associative CAM (Mode A + Mode B)
//   Mode A: Reused port-vector CAM (`>= 8` ports, `>= 8` queries) — hoists
//           `vTags` and `vValids1 = vValids & 1` once before first query!
//   Mode B: Contiguous entry-vector CAM (`>= 8` contiguous `dst[base+k]`)
//           with fused AVX2/SSE `((vTag == vQuery) & 1) & vValid & vEn` publish!
//   Strictly enforces `& 1` on `vpcmpeqb` BEFORE `& valid` (`E2.1`/`E2.2`/`NEG-1`)!
// =============================================================================

struct CamBinOp {
    std::string lhs;
    std::string a;
    std::string b;
    char op = 0; // '=' (==), '&', '|'
    std::size_t stmtIdx = 0;
};

inline std::optional<CamBinOp> parseU8BinOpStmt(const emit::ModelStatement& st, std::size_t stmtIdx) {
    const auto lines = splitLinesTrimmed(st.code);
    if (lines.size() != 1) return std::nullopt;
    std::string_view lhs, rhs;
    if (!parseSimpleAssign(lines[0], lhs, rhs)) return std::nullopt;
    if (!isValidIdentSv(lhs)) return std::nullopt;
    constexpr std::string_view kCast = "static_cast<std::uint8_t>(";
    if (!rhs.starts_with(kCast) || !rhs.ends_with(")")) return std::nullopt;
    auto inner = stripOuterParens(rhs.substr(kCast.size(), rhs.size() - kCast.size() - 1));
    constexpr std::string_view kU32 = "static_cast<std::uint32_t>(";
    if (!inner.starts_with(kU32) || !inner.ends_with(")")) return std::nullopt;

    auto trySplit = [&](std::string_view sep, char op) -> std::optional<CamBinOp> {
        const auto m = inner.find(sep, kU32.size());
        if (m == std::string_view::npos) return std::nullopt;
        const auto a = trimSv(inner.substr(kU32.size(), m - kU32.size()));
        const auto b = trimSv(inner.substr(m + sep.size(), inner.size() - m - sep.size() - 1));
        if (a.empty() || b.empty()) return std::nullopt;
        if (op == '=' && (a.find("static_cast<") != std::string_view::npos ||
                          b.find("static_cast<") != std::string_view::npos))
            return std::nullopt;
        return CamBinOp{std::string(lhs), std::string(a), std::string(b), op, stmtIdx};
    };
    if (auto r = trySplit(") == static_cast<std::uint32_t>(", '=')) return r;
    if (auto r = trySplit(") & static_cast<std::uint32_t>(", '&')) return r;
    if (auto r = trySplit(") | static_cast<std::uint32_t>(", '|')) return r;
    return std::nullopt;
}

inline bool runCamModeAPass(std::vector<emit::ModelStatement>& stmts,
                            ArrayLoopOptStats& stats,
                            std::size_t& uid) {
    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentsP13(stmts);
    P13WriteIndex writeIdx;
    writeIdx.build(stmts);

    // Track `const auto <v> = <arr[idx]>;` single-statement loads and `std::uint8_t <v>{};` decls.
    std::unordered_map<std::string, std::pair<std::string, std::size_t>> loadMap;
    std::unordered_set<std::string> u8Decls;
    std::unordered_map<std::string, std::size_t> defCount;
    std::unordered_map<std::string, CamBinOp> eqMap, andMap, orMap;

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        const auto lines = splitLinesTrimmed(stmts[i].code);
        for (const auto ln : lines) {
            if (ln.starts_with("std::uint8_t ") && ln.ends_with("{};")) {
                const auto v = trimSv(ln.substr(13, ln.size() - 16));
                if (isValidIdentSv(v)) u8Decls.insert(std::string(v));
            }
        }
        if (lines.size() != 1) continue;
        auto ln = lines[0];
        if (ln.starts_with("const auto ") && ln.ends_with(";")) {
            const auto eq = ln.find(" = ");
            if (eq != std::string_view::npos) {
                const auto v = trimSv(ln.substr(11, eq - 11));
                const auto rhs = trimSv(ln.substr(eq + 3, ln.size() - eq - 4));
                if (isValidIdentSv(v) && parseP13ArrayRef(rhs, /*allowFrame=*/true, /*allow2D=*/true)) {
                    loadMap[std::string(v)] = {std::string(rhs), i};
                    ++defCount[std::string(v)];
                }
            }
            continue;
        }
        if (auto bo = parseU8BinOpStmt(stmts[i], i)) {
            ++defCount[bo->lhs];
            if (bo->op == '=') eqMap[bo->lhs] = *bo;
            else if (bo->op == '&') andMap[bo->lhs] = *bo;
            else if (bo->op == '|') orMap[bo->lhs] = *bo;
        }
    }
    if (eqMap.size() < 8 || andMap.size() < 8 || orMap.size() < 7) return false;

    auto isSsa = [&](const std::string& v) {
        const auto it = defCount.find(v);
        return it != defCount.end() && it->second == 1U;
    };
    auto isSingleUse = [&](const std::string& v) {
        if (!isSsa(v)) return false;
        const auto it = idCounts.find(v);
        if (it == idCounts.end()) return false;
        const std::size_t expected = 2U + (u8Decls.contains(v) ? 1U : 0U);
        return it->second == expected;
    };

    // Identify OR-tree roots (OR outputs not consumed as single-use child of another OR).
    std::unordered_map<std::string, std::size_t> orParentCnt;
    for (const auto& [v, od] : orMap) {
        if (!isSsa(v)) continue;
        ++orParentCnt[od.a];
        ++orParentCnt[od.b];
    }

    struct CamQuery {
        std::string rootVar;
        std::size_t rootStmt = 0;
        std::size_t firstStmt = 0;
        std::string queryExpr;
        std::vector<std::string> tags;
        std::vector<std::string> valids;
        std::vector<std::size_t> tagCheckFrom;
        std::vector<std::size_t> valCheckFrom;
        std::vector<std::size_t> deadStmts;
        std::vector<std::string> deadVars;
    };

    const bool p15SmallCam = core::generationFlag("progsynth-p15-pla", true);
    const std::size_t minGroupQueries = p15SmallCam ? 4U : 8U;

    std::vector<CamQuery> queries;
    std::unordered_set<std::size_t> claimed;

    std::vector<std::pair<std::size_t, std::string>> roots;
    for (const auto& [v, od] : orMap) {
        if (!isSsa(v)) continue;
        if (orParentCnt[v] == 0 || !isSingleUse(v)) {
            roots.emplace_back(od.stmtIdx, v);
        }
    }
    std::sort(roots.begin(), roots.end());

    for (const auto& [rootStmt, rootVar] : roots) {
        if (claimed.contains(rootStmt)) continue;
        // Traverse OR tree collecting leaves (all must be `andMap` hits of `(valid & eq)`!)
        std::vector<std::string> leaves;
        std::vector<std::size_t> dStmts;
        std::vector<std::string> dVars;
        std::vector<std::string> stack{rootVar};
        bool ok = true;
        while (!stack.empty()) {
            const std::string cur = std::move(stack.back());
            stack.pop_back();
            const auto itOr = orMap.find(cur);
            if (itOr != orMap.end() && isSsa(cur) && (cur == rootVar || isSingleUse(cur))) {
                if (claimed.contains(itOr->second.stmtIdx)) { ok = false; break; }
                if (cur != rootVar) {
                    dStmts.push_back(itOr->second.stmtIdx);
                    dVars.push_back(cur);
                }
                stack.push_back(itOr->second.b);
                stack.push_back(itOr->second.a);
                if (leaves.size() + stack.size() > 32U) { ok = false; break; }
            } else {
                leaves.push_back(cur);
            }
        }
        if (!ok || leaves.size() < 8U || leaves.size() > 32U) continue;

        // Every leaf must be a single-use `andMap` entry `hit_p = valid_p & eq_p` (either operand order),
        // where `eq_p` is a single-use `eqMap` entry `tag_p == queryExpr` with ONE shared `queryExpr`!
        struct ResolvedOp {
            std::string expr;
            std::size_t defStmt = 0;
        };
        std::vector<std::pair<ResolvedOp, ResolvedOp>> eqPairs; // (op0, op1) resolved with def stmt
        std::vector<std::string> validExprs;
        std::vector<std::size_t> valFroms;
        std::size_t firstStmt = rootStmt;
        std::size_t firstEqStmt = rootStmt;
        for (const auto& lf : leaves) {
            const auto itA = andMap.find(lf);
            if (itA == andMap.end() || !isSingleUse(lf) || claimed.contains(itA->second.stmtIdx)) { ok = false; break; }
            dStmts.push_back(itA->second.stmtIdx);
            dVars.push_back(lf);
            firstStmt = std::min(firstStmt, itA->second.stmtIdx);

            // Identify which operand of AND is the `eqMap` var
            std::string eqVar, valRaw;
            if (eqMap.contains(itA->second.a) && isSingleUse(itA->second.a)) {
                eqVar = itA->second.a;
                valRaw = itA->second.b;
            } else if (eqMap.contains(itA->second.b) && isSingleUse(itA->second.b)) {
                eqVar = itA->second.b;
                valRaw = itA->second.a;
            } else {
                ok = false;
                break;
            }
            const auto& eqDef = eqMap[eqVar];
            if (claimed.contains(eqDef.stmtIdx)) { ok = false; break; }
            dStmts.push_back(eqDef.stmtIdx);
            dVars.push_back(eqVar);
            firstStmt = std::min(firstStmt, eqDef.stmtIdx);
            firstEqStmt = std::min(firstEqStmt, eqDef.stmtIdx);

            auto resolveLoad = [&](const std::string& tok, std::size_t useStmt) -> ResolvedOp {
                if (const auto itL = loadMap.find(tok); itL != loadMap.end() && isSsa(tok)) {
                    firstStmt = std::min(firstStmt, itL->second.second);
                    if (isSingleUse(tok)) {
                        dStmts.push_back(itL->second.second);
                        dVars.push_back(tok);
                    }
                    return {itL->second.first, itL->second.second};
                }
                return {tok, useStmt};
            };
            eqPairs.emplace_back(resolveLoad(eqDef.a, eqDef.stmtIdx), resolveLoad(eqDef.b, eqDef.stmtIdx));

            // P15E-2d: Also canonicalize single-use per-query `en_p = vA & vB` (`andMap`) when both
            // operands are stable identifiers/loads, unifying port valid signatures across queries!
            if (p15SmallCam) {
                if (const auto itVAnd = andMap.find(valRaw);
                    itVAnd != andMap.end() && isSingleUse(valRaw) && !claimed.contains(itVAnd->second.stmtIdx)) {
                    auto ra = resolveLoad(itVAnd->second.a, itVAnd->second.stmtIdx);
                    auto rb = resolveLoad(itVAnd->second.b, itVAnd->second.stmtIdx);
                    const bool aOk = (ra.defStmt <= itA->second.stmtIdx &&
                                      !writeIdx.hasWriteInOpenRange(ra.expr, ra.defStmt, rootStmt));
                    const bool bOk = (rb.defStmt <= itA->second.stmtIdx &&
                                      !writeIdx.hasWriteInOpenRange(rb.expr, rb.defStmt, rootStmt));
                    if (aOk && bOk && isValidIdentSv(ra.expr) && isValidIdentSv(rb.expr)) {
                        dStmts.push_back(itVAnd->second.stmtIdx);
                        dVars.push_back(valRaw);
                        firstStmt = std::min(firstStmt, itVAnd->second.stmtIdx);
                        std::string e0 = ra.expr, e1 = rb.expr;
                        if (e1 < e0) std::swap(e0, e1);
                        validExprs.push_back("static_cast<std::uint8_t>(static_cast<std::uint32_t>(" + e0 +
                                             ") & static_cast<std::uint32_t>(" + e1 + "))");
                        valFroms.push_back(std::min(ra.defStmt, rb.defStmt));
                        continue;
                    }
                }
            }
            auto rv = resolveLoad(valRaw, itA->second.stmtIdx);
            if (rv.defStmt < rootStmt &&
                writeIdx.hasWriteInOpenRange(rv.expr, rv.defStmt, rootStmt)) {
                ok = false;
                break;
            }
            validExprs.push_back(std::move(rv.expr));
            valFroms.push_back(rv.defStmt);
        }
        if (!ok) continue;

        // Identify the common `queryExpr` shared by ALL `eqPairs`!
        std::string queryExpr;
        const std::string& cand0 = eqPairs[0].first.expr;
        const std::string& cand1 = eqPairs[0].second.expr;
        auto checkCand = [&](const std::string& cand) -> bool {
            for (const auto& [x, y] : eqPairs) {
                if (x.expr != cand && y.expr != cand) return false;
            }
            return true;
        };
        if (checkCand(cand1)) queryExpr = cand1;
        else if (checkCand(cand0)) queryExpr = cand0;
        else continue;

        std::vector<std::string> tags;
        std::vector<std::size_t> tagFroms;
        tags.reserve(eqPairs.size());
        tagFroms.reserve(eqPairs.size());
        std::size_t queryEarliestStmt = firstEqStmt;
        for (const auto& [x, y] : eqPairs) {
            const auto& qOp = (x.expr == queryExpr) ? x : y;
            const auto& tOp = (x.expr == queryExpr) ? y : x;
            queryEarliestStmt = std::min(queryEarliestStmt, qOp.defStmt);
            if (tOp.defStmt < rootStmt && writeIdx.hasWriteInOpenRange(tOp.expr, tOp.defStmt, rootStmt)) {
                ok = false;
                break;
            }
            tags.push_back(tOp.expr);
            tagFroms.push_back(tOp.defStmt);
        }
        if (!ok) continue;
        if (writeIdx.hasWriteInOpenRange(queryExpr, queryEarliestStmt, rootStmt)) continue;

        queries.push_back(CamQuery{
            rootVar, rootStmt, firstStmt, std::move(queryExpr),
            std::move(tags), std::move(validExprs),
            std::move(tagFroms), std::move(valFroms),
            std::move(dStmts), std::move(dVars)});
    }

    if (queries.size() < minGroupQueries) return false;

    // Group queries by identical `(tags, valids)` signature!
    std::map<std::pair<std::vector<std::string>, std::vector<std::string>>, std::vector<std::size_t>> groups;
    for (std::size_t qi = 0; qi < queries.size(); ++qi) {
        groups[{queries[qi].tags, queries[qi].valids}].push_back(qi);
    }

    bool anyChanged = false;
    std::unordered_set<std::string> deadVarsAll;
    for (auto& [sig, qIdxs] : groups) {
        if (qIdxs.size() < minGroupQueries) continue;
        std::sort(qIdxs.begin(), qIdxs.end(), [&](std::size_t a, std::size_t b) {
            return queries[a].rootStmt < queries[b].rootStmt;
        });

        const auto& tags = sig.first;
        const auto& valids = sig.second;
        const std::size_t P = tags.size();
        const std::size_t vecW = (P > 16U) ? 32U : 16U;

        // P15E-2d: Hoist `vTags` & `vVal1` right before `queries[qIdxs.front()].rootStmt` (where Query 0
        // is evaluated!) rather than `queries[0].firstStmt`, so SSA port `tag_p`/`valid_p` definitions
        // interleaved inside Query 0's statement window (`[firstStmt, rootStmt)`) have already executed!
        const std::size_t hoistStmt = p15SmallCam
            ? queries[qIdxs.front()].rootStmt
            : [&]() {
                  std::size_t ms = SIZE_MAX;
                  for (std::size_t qi : qIdxs) ms = std::min(ms, queries[qi].firstStmt);
                  return ms;
              }();
        const std::size_t maxStmt = queries[qIdxs.back()].rootStmt;

        // Verify ZERO intervening writes to ANY tag or valid operand from Query 0's read point through `maxStmt`!
        bool invariant = true;
        auto checkInvariantExpr = [&](const std::string& expr, std::size_t fromStmt) -> bool {
            const std::size_t lo = std::min(fromStmt, hoistStmt);
            if (auto r = parseP13ArrayRef(expr, /*allowFrame=*/true, /*allow2D=*/true)) {
                return !writeIdx.hasWriteInOpenRange(r->prefix, lo, maxStmt);
            }
            if (isValidIdentSv(expr)) {
                return !writeIdx.hasWriteInOpenRange(expr, lo, maxStmt);
            }
            // Compound `static_cast<std::uint8_t>(static_cast<std::uint32_t>(e0) & static_cast<std::uint32_t>(e1))`
            constexpr std::string_view kPfx = "static_cast<std::uint8_t>(static_cast<std::uint32_t>(";
            constexpr std::string_view kMid = ") & static_cast<std::uint32_t>(";
            constexpr std::string_view kSfx = "))";
            const std::string_view sv(expr);
            if (p15SmallCam && sv.starts_with(kPfx) && sv.ends_with(kSfx)) {
                const auto mid = sv.find(kMid, kPfx.size());
                if (mid != std::string_view::npos) {
                    const auto e0 = sv.substr(kPfx.size(), mid - kPfx.size());
                    const auto e1 = sv.substr(mid + kMid.size(), sv.size() - (mid + kMid.size()) - kSfx.size());
                    if (isValidIdentSv(e0) && isValidIdentSv(e1)) {
                        return !writeIdx.hasWriteInOpenRange(std::string(e0), lo, maxStmt) &&
                               !writeIdx.hasWriteInOpenRange(std::string(e1), lo, maxStmt);
                    }
                }
            }
            return false;
        };
        const auto& qFirst = queries[qIdxs.front()];
        for (std::size_t p = 0; p < P; ++p) {
            if (!checkInvariantExpr(tags[p], qFirst.tagCheckFrom[p]) ||
                !checkInvariantExpr(valids[p], qFirst.valCheckFrom[p])) {
                invariant = false;
                break;
            }
        }
        if (!invariant) continue;

        // Check if `tags` / `valids` are contiguous `arr[base + 0..P-1]` for fast memcpy load!
        auto checkContiguous = [](const std::vector<std::string>& vec) -> std::optional<IndexedArrayRef> {
            auto r0 = parseP13ArrayRef(vec[0], /*allowFrame=*/true, /*allow2D=*/false);
            if (!r0) return std::nullopt;
            for (std::size_t k = 1; k < vec.size(); ++k) {
                auto rk = parseP13ArrayRef(vec[k], /*allowFrame=*/true, /*allow2D=*/false);
                if (!rk || rk->prefix != r0->prefix || rk->index != r0->index + k) return std::nullopt;
            }
            return r0;
        };
        const auto contigTags = checkContiguous(tags);
        const auto contigValids = checkContiguous(valids);

        const std::size_t gid = uid++;
        const std::string vTy = "GrhPsCamV_" + std::to_string(gid);
        const std::string sTy = "GrhPsCamS_" + std::to_string(gid);
        const std::string vTagsName = "grh_ps_cam_t_" + std::to_string(gid);
        const std::string vVal1Name = "grh_ps_cam_v_" + std::to_string(gid);
        const std::string vZeroName = "grh_ps_cam_z_" + std::to_string(gid);

        // Build hoisted vector setup right before `minStmt`!
        std::string hoist;
        hoist.reserve(1024);
        hoist += "using " + vTy + " = std::uint8_t __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
        hoist += "using " + sTy + " = char __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
        hoist += "const " + vTy + " " + vZeroName + "{};\n";
        if (contigTags) {
            hoist += vTy + " " + vTagsName + "{}; if constexpr (sizeof(" + tags[0] + ") == 1U) { "
                     "__builtin_memcpy(&" + vTagsName + ", &" + contigTags->prefix + "[" +
                     std::to_string(contigTags->index) + "], " + std::to_string(P) + "U); } else { " +
                     vTagsName + " = " + vTy + "{";
            for (std::size_t k = 0; k < vecW; ++k) {
                if (k) hoist += ", ";
                hoist += (k < P) ? ("static_cast<std::uint8_t>(" + tags[k] + ")") : "0U";
            }
            hoist += "}; }\n";
        } else {
            hoist += "const " + vTy + " " + vTagsName + " = {";
            for (std::size_t k = 0; k < vecW; ++k) {
                if (k) hoist += ", ";
                hoist += (k < P) ? ("static_cast<std::uint8_t>(" + tags[k] + ")") : "0U";
            }
            hoist += "};\n";
        }
        if (contigValids) {
            hoist += vTy + " " + vVal1Name + "{}; if constexpr (sizeof(" + valids[0] + ") == 1U) { "
                     "__builtin_memcpy(&" + vVal1Name + ", &" + contigValids->prefix + "[" +
                     std::to_string(contigValids->index) + "], " + std::to_string(P) + "U); } else { " +
                     vVal1Name + " = " + vTy + "{";
            for (std::size_t k = 0; k < vecW; ++k) {
                if (k) hoist += ", ";
                hoist += (k < P) ? ("static_cast<std::uint8_t>(" + valids[k] + ")") : "0U";
            }
            hoist += "}; }\n";
            hoist += vVal1Name + " = " + vVal1Name + " & static_cast<std::uint8_t>(1U);\n";
        } else {
            hoist += "const " + vTy + " " + vVal1Name + " = {";
            for (std::size_t k = 0; k < vecW; ++k) {
                if (k) hoist += ", ";
                hoist += (k < P) ? ("static_cast<std::uint8_t>(static_cast<std::uint8_t>(" + valids[k] + ") & 1U)") : "0U";
            }
            hoist += "};\n";
        }

        // Verify none of the query statements are already claimed
        bool overlap = false;
        for (std::size_t qi : qIdxs) {
            const auto& q = queries[qi];
            if (claimed.contains(q.rootStmt)) { overlap = true; break; }
            for (std::size_t ds : q.deadStmts) {
                if (claimed.contains(ds)) { overlap = true; break; }
            }
            if (overlap) break;
        }
        if (overlap) continue;

        // Apply rewrites!
        for (std::size_t qi : qIdxs) {
            const auto& q = queries[qi];
            claimed.insert(q.rootStmt);
            for (std::size_t ds : q.deadStmts) {
                claimed.insert(ds);
                stmts[ds].code.clear();
                stmts[ds].origin.reset();
            }
            for (const auto& dv : q.deadVars) deadVarsAll.insert(dv);

            std::string rep;
            rep.reserve(512);
            rep += "{\n";
            rep += "if constexpr (std::is_same_v<std::remove_cvref_t<decltype(" + q.queryExpr + ")>, std::uint8_t>";
            if (contigTags) {
                rep += " && std::is_same_v<std::remove_cvref_t<decltype(" + tags[0] + ")>, std::uint8_t>";
            } else {
                for (std::size_t p = 0; p < P; ++p) {
                    rep += " && std::is_same_v<std::remove_cvref_t<decltype(" + tags[p] + ")>, std::uint8_t>";
                }
            }
            rep += ") {\n";
            rep += "const std::uint8_t grh_q = static_cast<std::uint8_t>(" + q.queryExpr + ");\n";
            rep += "const " + vTy + " vq = ";
            rep += "{";
            for (std::size_t k = 0; k < vecW; ++k) {
                if (k) rep += ",";
                rep += "grh_q";
            }
            rep += "};\n";
            // Z3 E2.1 + NEG-1 exact: `(veq & (vValid & 1)) != 0`!
            rep += "const " + vTy + " vhit = __builtin_bit_cast(" + vTy + ", " + vTagsName + " == vq) & " + vVal1Name + ";\n";
            if (vecW == 32U) {
                rep += "#if defined(__AVX2__)\n";
                rep += q.rootVar + " = static_cast<std::uint8_t>(__builtin_ia32_pmovmskb256(__builtin_bit_cast(" +
                       sTy + ", static_cast<" + vTy + ">(vhit != " + vZeroName + "))) != 0);\n";
                rep += "#else\n";
            } else {
                rep += "#if defined(__SSE2__)\n";
                rep += q.rootVar + " = static_cast<std::uint8_t>(__builtin_ia32_pmovmskb128(__builtin_bit_cast(" +
                       sTy + ", static_cast<" + vTy + ">(vhit != " + vZeroName + "))) != 0);\n";
                rep += "#else\n";
            }
            rep += "std::uint8_t h = 0U; for (std::size_t k = 0; k < " + std::to_string(P) + "U; ++k) h |= vhit[k]; " +
                   q.rootVar + " = h;\n";
            rep += "#endif\n";
            rep += "} else {\n";
            rep += "std::uint8_t h = 0U;\n";
            for (std::size_t p = 0; p < P; ++p) {
                rep += "h |= static_cast<std::uint8_t>(static_cast<std::uint32_t>(" + valids[p] +
                       ") & static_cast<std::uint32_t>(static_cast<std::uint32_t>(" + tags[p] +
                       ") == static_cast<std::uint32_t>(" + q.queryExpr + ")));\n";
            }
            rep += q.rootVar + " = h;\n";
            rep += "}\n}\n";
            stmts[q.rootStmt].code = std::move(rep);
        }

        // Prepend hoist right before the earliest non-empty statement at or after `hoistStmt`!
        std::size_t hoistTarget = hoistStmt;
        while (hoistTarget < stmts.size() && stmts[hoistTarget].code.empty()) ++hoistTarget;
        if (hoistTarget < stmts.size()) {
            stmts[hoistTarget].code = hoist + stmts[hoistTarget].code;
        }

        ++stats.p13CamModeAGroups;
        stats.p13CamModeAQueries += qIdxs.size();
        anyChanged = true;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
        sweepDeadDecls(stmts, deadVarsAll);
    }
    return anyChanged;
}

// Mode B: Contiguous entry-vector CAM (`>= 8` contiguous `dst[base+k]`)!
// Matches consecutive entry publish blocks of the form:
//   `eq_k = (tag_k == query_k);`
//   [optional: `ve_k = (en_k & valid_k);`]
//   `{ auto next = (eq_k & ve_k); chgVar |= (next != dst[base+k]); dst[base+k] = next; }`
inline bool runCamModeBPass(std::vector<emit::ModelStatement>& stmts,
                            ArrayLoopOptStats& stats,
                            std::size_t& uid) {
    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentsP13(stmts);

    std::unordered_set<std::string> u8Decls;
    std::unordered_map<std::string, std::size_t> defCount;
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        for (const auto ln : splitLinesTrimmed(stmts[i].code)) {
            if (ln.starts_with("std::uint8_t ") && ln.ends_with("{};")) {
                const auto v = trimSv(ln.substr(13, ln.size() - 16));
                if (isValidIdentSv(v)) u8Decls.insert(std::string(v));
            }
            std::string_view lhs, rhs;
            if (parseSimpleAssign(ln, lhs, rhs) && isValidIdentSv(lhs)) {
                ++defCount[std::string(lhs)];
            }
        }
    }

    auto isSingleUse = [&](const std::string& v) {
        const auto dc = defCount.find(v);
        if (dc == defCount.end() || dc->second != 1U) return false;
        const auto ic = idCounts.find(v);
        if (ic == idCounts.end()) return false;
        return ic->second == 2U + (u8Decls.contains(v) ? 1U : 0U);
    };

    struct ModeBLane {
        std::size_t startStmt = 0;
        std::size_t endStmt = 0;
        std::string tagExpr;
        std::string queryExpr;
        std::string validExpr;
        std::string enableExpr; // "1U" if 2-operand `(eq & valid)` without separate enable
        std::string dstPrefix;
        std::size_t dstIndex = 0;
        std::string chgVar;
        std::vector<std::string> deadVars;
        std::vector<std::size_t> hoistLoadStmts; // intervening `const auto grh_load_* = ...;` to preserve before block!
    };

    auto parseModeBLane = [&](std::size_t s0) -> std::optional<ModeBLane> {
        if (s0 >= stmts.size() || depths[s0] != 0) return std::nullopt;
        auto eqOp = parseU8BinOpStmt(stmts[s0], s0);
        if (!eqOp || eqOp->op != '=' || !isSingleUse(eqOp->lhs)) return std::nullopt;

        std::vector<std::size_t> hoistLoads;
        std::vector<std::string> hoistRhsPrefixes;
        std::size_t cur = s0 + 1;
        while (cur < stmts.size() && stmts[cur].code.empty()) ++cur;
        while (cur < stmts.size() && depths[cur] == 0) {
            const auto ls = splitLinesTrimmed(stmts[cur].code);
            if (ls.size() == 1 && ls[0].starts_with("const auto ") && ls[0].ends_with(";")) {
                const auto eq = ls[0].find(" = ");
                if (eq != std::string_view::npos) {
                    const auto lhsId = trimSv(ls[0].substr(11, eq - 11));
                    const auto rhsExpr = trimSv(ls[0].substr(eq + 3, ls[0].size() - eq - 4));
                    if (isValidIdentSv(lhsId)) {
                        if (auto ref = parseP13ArrayRef(rhsExpr, /*allowFrame=*/true, /*allow2D=*/true)) {
                            hoistLoads.push_back(cur);
                            hoistRhsPrefixes.push_back(std::move(ref->prefix));
                            ++cur;
                            continue;
                        }
                    }
                }
            }
            break;
        }
        if (cur >= stmts.size() || depths[cur] != 0) return std::nullopt;

        // Optional `ve_k = (en_k & valid_k);`
        std::optional<CamBinOp> veOp;
        if (auto op = parseU8BinOpStmt(stmts[cur], cur); op && op->op == '&' && isSingleUse(op->lhs)) {
            veOp = std::move(*op);
            ++cur;
            while (cur < stmts.size() && stmts[cur].code.empty()) ++cur;
        }
        if (cur >= stmts.size() || depths[cur] != 0) return std::nullopt;

        // Final publish block:
        //   auto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(<eq>) & static_cast<std::uint32_t>(<ve>)));
        //   <chgVar> |= static_cast<std::uint8_t>(next != <dst>);
        //   <dst> = next;
        const auto pubLines = extractInnerLines(stmts[cur].code);
        if (pubLines.size() != 3) return std::nullopt;
        if (!pubLines[2].ends_with(" = next;")) return std::nullopt;
        const auto dstSv = trimSv(pubLines[2].substr(0, pubLines[2].size() - 8));
        auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/false);
        if (!dstRef) return std::nullopt;

        const std::string expectChg = " |= static_cast<std::uint8_t>(next != " + std::string(dstSv) + ");";
        if (!pubLines[1].ends_with(expectChg)) return std::nullopt;
        const auto chgVar = trimSv(pubLines[1].substr(0, pubLines[1].size() - expectChg.size()));
        if (!isValidIdentSv(chgVar)) return std::nullopt;

        constexpr std::string_view kNext = "auto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(";
        constexpr std::string_view kMid  = ") & static_cast<std::uint32_t>(";
        if (!pubLines[0].starts_with(kNext) || !pubLines[0].ends_with(")));")) return std::nullopt;
        const auto mPos = pubLines[0].find(kMid, kNext.size());
        if (mPos == std::string_view::npos) return std::nullopt;
        const std::string opA(trimSv(pubLines[0].substr(kNext.size(), mPos - kNext.size())));
        const std::string opB(trimSv(pubLines[0].substr(mPos + kMid.size(), pubLines[0].size() - mPos - kMid.size() - 4)));

        std::string otherOp;
        if (opA == eqOp->lhs) otherOp = opB;
        else if (opB == eqOp->lhs) otherOp = opA;
        else return std::nullopt;

        std::string validExpr, enableExpr;
        std::vector<std::string> dVars{eqOp->lhs};
        if (veOp && otherOp == veOp->lhs) {
            enableExpr = veOp->a;
            validExpr = veOp->b;
            dVars.push_back(veOp->lhs);
        } else if (!veOp) {
            validExpr = otherOp;
            enableExpr = "1U";
        } else {
            return std::nullopt;
        }

        auto touchesDst = [&](const std::string& e) {
            return e.find(dstRef->prefix) != std::string::npos;
        };
        if (touchesDst(eqOp->a) || touchesDst(eqOp->b) || touchesDst(validExpr) || touchesDst(enableExpr))
            return std::nullopt;
        for (const auto& hp : hoistRhsPrefixes) {
            if (touchesDst(hp)) return std::nullopt;
        }

        return ModeBLane{
            s0, cur, eqOp->a, eqOp->b, std::move(validExpr), std::move(enableExpr),
            std::move(dstRef->prefix), dstRef->index, std::string(chgVar),
            std::move(dVars), std::move(hoistLoads)};
    };

    bool anyChanged = false;
    std::unordered_set<std::string> deadVarsAll;
    std::size_t i = 0;
    while (i < stmts.size()) {
        auto first = parseModeBLane(i);
        if (!first) { ++i; continue; }

        std::vector<ModeBLane> run;
        run.push_back(std::move(*first));
        std::size_t j = run.back().endStmt + 1;
        while (j < stmts.size()) {
            if (stmts[j].code.empty()) { ++j; continue; }
            auto nxt = parseModeBLane(j);
            if (!nxt) break;
            const auto& prev = run.back();
            if (nxt->dstPrefix != prev.dstPrefix || nxt->dstIndex != prev.dstIndex + 1U) break;
            run.push_back(std::move(*nxt));
            j = run.back().endStmt + 1;
        }

        if (run.size() < 8U) {
            i = run.back().endStmt + 1;
            continue;
        }

        const std::size_t firstPos = run.front().startStmt;
        const std::size_t lastPos = run.back().endStmt;
        std::string out;
        out.reserve(2048 + run.size() * 96);

        // Emit any hoisted `const auto grh_load_* = ...;` BEFORE the vector block so they remain in outer scope!
        for (const auto& ln : run) {
            for (std::size_t ls : ln.hoistLoadStmts) {
                out += stmts[ls].code;
                if (!out.empty() && out.back() != '\n') out.push_back('\n');
            }
            for (const auto& dv : ln.deadVars) deadVarsAll.insert(dv);
        }

        out += "{\n";
        out += "auto* const grh_ps_cb_dst = &" + run.front().dstPrefix + "[" + std::to_string(run.front().dstIndex) + "];\n";
        std::size_t off = 0;
        while (off < run.size()) {
            const std::size_t rem = run.size() - off;
            const std::size_t chunkW = (rem >= 32U) ? 32U : (rem >= 17U ? rem : (rem >= 16U ? 16U : rem));
            const bool use32 = (chunkW > 16U);
            const std::size_t vecW = use32 ? 32U : 16U;
            const std::uint32_t laneMask = (chunkW == 32U) ? 0xFFFFFFFFU : ((1U << chunkW) - 1U);
            const std::size_t cid = uid++;

            out += "{\n";
            out += "if constexpr (std::is_same_v<std::remove_cvref_t<decltype(grh_ps_cb_dst[0])>, std::uint8_t>";
            std::unordered_set<std::string> checkedSizes;
            for (std::size_t k = 0; k < chunkW; ++k) {
                if (checkedSizes.insert(run[off + k].tagExpr).second)
                    out += " && std::is_same_v<std::remove_cvref_t<decltype(" + run[off + k].tagExpr + ")>, std::uint8_t>";
                if (checkedSizes.insert(run[off + k].queryExpr).second)
                    out += " && std::is_same_v<std::remove_cvref_t<decltype(" + run[off + k].queryExpr + ")>, std::uint8_t>";
            }
            out += ") {\n";
            out += "using V = std::uint8_t __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            out += "using S = char __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            auto emitVecInit = [&](const char* name, auto getter) {
                out += "const V " + std::string(name) + " = {";
                for (std::size_t k = 0; k < vecW; ++k) {
                    if (k) out += ",";
                    out += (k < chunkW) ? ("static_cast<std::uint8_t>(" + getter(run[off + k]) + ")") : "0U";
                }
                out += "};\n";
            };
            emitVecInit("vTag", [](const ModeBLane& l) { return l.tagExpr; });
            emitVecInit("vQry", [](const ModeBLane& l) { return l.queryExpr; });
            emitVecInit("vVal", [](const ModeBLane& l) { return l.validExpr; });
            emitVecInit("vEn",  [](const ModeBLane& l) { return l.enableExpr; });

            // Z3 E2.2 + NEG-1 exact: `((vTag == vQry) & 1) & vVal & vEn`!
            out += "const V vn = (__builtin_bit_cast(V, vTag == vQry) & static_cast<std::uint8_t>(1U)) & vVal & vEn;\n";
            out += "V vo{};\n";
            out += "__builtin_memcpy(&vo, grh_ps_cb_dst + " + std::to_string(off) + "U, " + std::to_string(chunkW) + "U);\n";
            out += "__builtin_memcpy(grh_ps_cb_dst + " + std::to_string(off) + "U, &vn, " + std::to_string(chunkW) + "U);\n";
            if (use32) {
                out += "#if defined(__AVX2__)\n";
                out += "const std::uint32_t dm_" + std::to_string(cid) +
                       " = (~static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256(__builtin_bit_cast(S, static_cast<V>(vo == vn))))) & " +
                       std::to_string(laneMask) + "U;\n";
                out += "#else\n";
            } else {
                out += "#if defined(__SSE2__)\n";
                out += "const std::uint32_t dm_" + std::to_string(cid) +
                       " = (~static_cast<std::uint32_t>(__builtin_ia32_pmovmskb128(__builtin_bit_cast(S, static_cast<V>(vo == vn))))) & " +
                       std::to_string(laneMask) + "U;\n";
                out += "#else\n";
            }
            out += "std::uint32_t dm_" + std::to_string(cid) + " = 0U; for (std::size_t q = 0; q < " +
                   std::to_string(chunkW) + "U; ++q) dm_" + std::to_string(cid) +
                   " |= (static_cast<std::uint32_t>(vo[q] != vn[q]) << q);\n";
            out += "#endif\n";

            std::map<std::string, std::uint32_t> chgMasks;
            for (std::size_t k = 0; k < chunkW; ++k) {
                chgMasks[run[off + k].chgVar] |= (1U << k);
            }
            for (const auto& [cv, cm] : chgMasks) {
                out += cv + " |= static_cast<std::uint8_t>((dm_" + std::to_string(cid) + " & " +
                       std::to_string(cm) + "U) != 0U);\n";
            }
            out += "} else {\n";
            for (std::size_t k = 0; k < chunkW; ++k) {
                const auto& l = run[off + k];
                out += "{ const std::uint8_t next = static_cast<std::uint8_t>("
                       "static_cast<std::uint32_t>(static_cast<std::uint32_t>(" + l.tagExpr +
                       ") == static_cast<std::uint32_t>(" + l.queryExpr +
                       ")) & static_cast<std::uint32_t>(" + l.validExpr +
                       ") & static_cast<std::uint32_t>(" + l.enableExpr + ")); " +
                       l.chgVar + " |= static_cast<std::uint8_t>(next != grh_ps_cb_dst[" +
                       std::to_string(off + k) + "U]); grh_ps_cb_dst[" +
                       std::to_string(off + k) + "U] = next; }\n";
            }
            out += "}\n}\n";
            off += chunkW;
        }
        out += "}\n";

        auto merged = mergeStmtOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(out), std::move(merged));
        for (std::size_t k = firstPos + 1; k <= lastPos; ++k) {
            stmts[k].code.clear();
            stmts[k].origin.reset();
        }
        ++stats.p13CamModeBRuns;
        stats.p13CamModeBLanes += run.size();
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
        sweepDeadDecls(stmts, deadVarsAll);
    }
    return anyChanged;
}

inline bool runCamSimdPass(std::vector<emit::ModelStatement>& stmts,
                           ArrayLoopOptStats& stats,
                           std::size_t& uid) {
    if (!core::generationFlag("progsynth-p13-cam", true)) return false;
    bool changed = false;
    if (runCamModeAPass(stmts, stats, uid)) changed = true;
    if (runCamModeBPass(stmts, stats, uid)) changed = true;
    return changed;
}

// =============================================================================
// ENGINE 4 (P13E-4a): Dedicated Frame-Aware Read-Only Dot-OR + True 8B SWAR/SSE
//   - Does NOT modify `parseAffineByteRef()` in `p8-wave1.hpp`!
//   - Accepts `frame.grh_locals_*[idx]` as well as storage/state/shadow/snap refs.
//   - Strictly checks `(0 - static_cast<uint32_t>(cond_bool)) & data` where
//     `cond_bool` is PROVEN boolean `{0, 1}` (`bool` decl, inline `!= 0`, or
//     comparison/1-bit mask SSA def) — REJECTS raw non-boolean `uint8_t` (`NEG-4`)!
//   - True 8-byte SWAR (`uint64_t`) for 8-term contiguous raw AND-OR + 16B SSE/VEX
//     for 8..16 terms + 32B AVX2/VEX for 17+ terms (`0 EVEX`, `0 %zmm`)!
// =============================================================================

inline bool runFrameDotOrPass(std::vector<emit::ModelStatement>& stmts,
                              ArrayLoopOptStats& stats,
                              std::size_t& uid) {
    if (!core::generationFlag("progsynth-p13-frame-dotor", true)) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentsP13(stmts);
    P13WriteIndex writeIdx;
    writeIdx.build(stmts);

    struct BoolGateInfo {
        std::string condExpr; // guaranteed {0, 1} boolean expression (or `selExpr` if `isNeZero`)
        std::string dataExpr;
        bool isInlineNeZero = false;
        std::size_t stmtIdx = 0;
    };
    struct RawAndInfo {
        std::string a;
        std::string b;
        std::size_t stmtIdx = 0;
    };
    struct OrNodeInfo {
        std::string a;
        std::string b;
        std::size_t stmtIdx = 0;
    };

    std::unordered_set<std::string> boolDeclaredVars;
    std::unordered_set<std::string> u8DeclaredVars;
    std::unordered_set<std::string> provenBoolVars;
    std::unordered_map<std::string, std::size_t> defCounts;
    std::unordered_map<std::string, BoolGateInfo> boolGates;
    std::unordered_map<std::string, RawAndInfo> rawAnds;
    std::unordered_map<std::string, OrNodeInfo> orNodes;

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        const auto lines = splitLinesTrimmed(stmts[i].code);
        for (const auto ln : lines) {
            if (ln.starts_with("bool ") && ln.ends_with("{};")) {
                const auto v = trimSv(ln.substr(5, ln.size() - 8));
                if (isValidIdentSv(v)) {
                    boolDeclaredVars.insert(std::string(v));
                    provenBoolVars.insert(std::string(v));
                }
            } else if (ln.starts_with("const bool ") && ln.find(" = ") != std::string_view::npos) {
                const auto eq = ln.find(" = ");
                const auto v = trimSv(ln.substr(11, eq - 11));
                if (isValidIdentSv(v)) {
                    boolDeclaredVars.insert(std::string(v));
                    provenBoolVars.insert(std::string(v));
                }
            } else if (ln.starts_with("std::uint8_t ") && ln.ends_with("{};")) {
                const auto v = trimSv(ln.substr(13, ln.size() - 16));
                if (isValidIdentSv(v)) u8DeclaredVars.insert(std::string(v));
            }
        }
        if (lines.size() != 1) continue;
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(lines[0], lhs, rhs)) continue;
        const std::string lhsStr(lhs);
        ++defCounts[lhsStr];

        auto isTopLevelBoolExpr = [](std::string_view e) -> bool {
            e = stripOuterParens(e);
            if (e.empty()) return false;
            auto hasTopLevelOp = [](std::string_view sv, std::string_view op, std::size_t& posOut) -> bool {
                int depth = 0;
                for (std::size_t k = 0; k + op.size() <= sv.size(); ++k) {
                    const char c = sv[k];
                    if (c == '(' || c == '[') ++depth;
                    else if (c == ')' || c == ']') { if (--depth < 0) return false; }
                    else if (depth == 0 && sv.substr(k, op.size()) == op) {
                        posOut = k;
                        return true;
                    }
                }
                return false;
            };
            auto hasAnyTopLevelNonCmpOp = [](std::string_view sv) -> bool {
                int depth = 0;
                for (std::size_t k = 0; k < sv.size(); ++k) {
                    const char c = sv[k];
                    if (c == '(' || c == '[') ++depth;
                    else if (c == ')' || c == ']') { if (--depth < 0) return true; }
                    else if (depth == 0) {
                        if (c == '|' || c == '&' || c == '^' || c == '+' || c == '-' || c == '*' || c == '/' || c == '?' || c == ':')
                            return true;
                    }
                }
                return depth != 0;
            };
            if (e.starts_with("!(") && e.ends_with(")")) {
                int depth = 0;
                bool wrapsAll = true;
                for (std::size_t k = 1; k + 1 < e.size(); ++k) {
                    if (e[k] == '(') ++depth;
                    else if (e[k] == ')') { --depth; if (depth == 0) { wrapsAll = false; break; } }
                }
                if (wrapsAll) return true;
            }
            if (e.ends_with(" & 0x1ULL") || e.ends_with(" & 1U") || e.ends_with(" & 1ULL")) {
                const auto amp = e.rfind(" & ");
                const auto lhsPart = trimSv(e.substr(0, amp));
                int depth = 0;
                bool okAnd = !lhsPart.empty();
                for (char c : lhsPart) {
                    if (c == '(' || c == '[') ++depth;
                    else if (c == ')' || c == ']') { if (--depth < 0) { okAnd = false; break; } }
                    else if (depth == 0 && (c == '|' || c == '^' || c == '?' || c == ':')) { okAnd = false; break; }
                }
                if (okAnd && depth == 0) return true;
            }
            std::size_t pos = 0;
            if ((hasTopLevelOp(e, " != ", pos) || hasTopLevelOp(e, " == ", pos)) && !hasAnyTopLevelNonCmpOp(e)) {
                return true;
            }
            return false;
        };

        // Track SSA variables proven to hold strictly {0, 1}
        constexpr std::string_view kU8Cast = "static_cast<std::uint8_t>(";
        if (!rhs.starts_with(kU8Cast) || !rhs.ends_with(")")) continue;
        auto inner = stripOuterParens(rhs.substr(kU8Cast.size(), rhs.size() - kU8Cast.size() - 1));

        if (isTopLevelBoolExpr(inner)) {
            provenBoolVars.insert(lhsStr);
        }

        // Bool-gated term: `(0 - static_cast<std::uint32_t>(<cond>)) & static_cast<std::uint32_t>(<data>)`
        constexpr std::string_view kGatePfx = "(0 - static_cast<std::uint32_t>(";
        constexpr std::string_view kGateMid = ")) & static_cast<std::uint32_t>(";
        if (inner.starts_with(kGatePfx) && inner.ends_with(")")) {
            const auto mid = inner.find(kGateMid, kGatePfx.size());
            if (mid != std::string_view::npos) {
                const auto cExpr = trimSv(inner.substr(kGatePfx.size(), mid - kGatePfx.size()));
                const auto dExpr = trimSv(inner.substr(mid + kGateMid.size(), inner.size() - mid - kGateMid.size() - 1));
                if (!cExpr.empty() && !dExpr.empty()) {
                    // STRICT Z3 E4.2 + NEG-4 SOUNDNESS CHECK:
                    auto cStrip = stripOuterParens(cExpr);
                    if (cStrip.ends_with(" != 0") && isTopLevelBoolExpr(cStrip)) {
                        const auto selExpr = trimSv(cStrip.substr(0, cStrip.size() - 5));
                        if (!selExpr.empty()) {
                            boolGates[lhsStr] = BoolGateInfo{std::string(selExpr), std::string(dExpr), true, i};
                            continue;
                        }
                    } else if (isValidIdentSv(cStrip) && provenBoolVars.contains(std::string(cStrip))) {
                        boolGates[lhsStr] = BoolGateInfo{std::string(cStrip), std::string(dExpr), false, i};
                        continue;
                    }
                    // Otherwise REJECT (non-boolean raw uint8_t like `NEG-4`: s=2, d=1)!
                    continue;
                }
            }
        }

        // Raw byte-AND or byte-OR: `static_cast<std::uint32_t>(a) &/| static_cast<std::uint32_t>(b)`
        constexpr std::string_view kU32 = "static_cast<std::uint32_t>(";
        if (inner.starts_with(kU32) && inner.ends_with(")")) {
            constexpr std::string_view kAnd = ") & static_cast<std::uint32_t>(";
            constexpr std::string_view kOr  = ") | static_cast<std::uint32_t>(";
            if (const auto m = inner.find(kAnd, kU32.size()); m != std::string_view::npos) {
                const auto a = trimSv(inner.substr(kU32.size(), m - kU32.size()));
                const auto b = trimSv(inner.substr(m + kAnd.size(), inner.size() - m - kAnd.size() - 1));
                if (!a.empty() && !b.empty()) {
                    rawAnds[lhsStr] = RawAndInfo{std::string(a), std::string(b), i};
                    continue;
                }
            }
            if (const auto m = inner.find(kOr, kU32.size()); m != std::string_view::npos) {
                const auto a = trimSv(inner.substr(kU32.size(), m - kU32.size()));
                const auto b = trimSv(inner.substr(m + kOr.size(), inner.size() - m - kOr.size() - 1));
                if (!a.empty() && !b.empty()) {
                    orNodes[lhsStr] = OrNodeInfo{std::string(a), std::string(b), i};
                    continue;
                }
            }
        }
    }

    if (orNodes.size() < 7U) return false;

    auto isSsa = [&](const std::string& v) {
        const auto it = defCounts.find(v);
        return it != defCounts.end() && it->second == 1U;
    };
    auto isSingleUse = [&](const std::string& v) {
        if (!isSsa(v)) return false;
        const auto it = idCounts.find(v);
        if (it == idCounts.end()) return false;
        const std::size_t expected = 2U + (u8DeclaredVars.contains(v) ? 1U : 0U);
        return it->second == expected;
    };

    std::unordered_map<std::string, std::size_t> orParentCnt;
    for (const auto& [v, od] : orNodes) {
        if (!isSsa(v)) continue;
        ++orParentCnt[od.a];
        ++orParentCnt[od.b];
    }

    std::vector<std::pair<std::size_t, std::string>> roots;
    for (const auto& [v, od] : orNodes) {
        if (!isSsa(v)) continue;
        if (orParentCnt[v] == 0 || !isSingleUse(v)) {
            roots.emplace_back(od.stmtIdx, v);
        }
    }
    std::sort(roots.begin(), roots.end());

    bool anyChanged = false;
    std::unordered_set<std::size_t> claimed;
    std::unordered_set<std::string> deadVarsAll;

    for (const auto& [rootStmt, rootVar] : roots) {
        if (claimed.contains(rootStmt)) continue;

        std::vector<std::string> leaves;
        std::vector<std::size_t> dStmts;
        std::vector<std::string> dVars;
        std::vector<std::string> stack{rootVar};
        bool ok = true;
        while (!stack.empty()) {
            const std::string cur = std::move(stack.back());
            stack.pop_back();
            const auto itOr = orNodes.find(cur);
            if (itOr != orNodes.end() && isSsa(cur) && (cur == rootVar || isSingleUse(cur))) {
                if (claimed.contains(itOr->second.stmtIdx)) { ok = false; break; }
                if (cur != rootVar) {
                    dStmts.push_back(itOr->second.stmtIdx);
                    dVars.push_back(cur);
                }
                stack.push_back(itOr->second.b);
                stack.push_back(itOr->second.a);
                if (leaves.size() + stack.size() > 256U) { ok = false; break; }
            } else {
                leaves.push_back(cur);
            }
        }
        if (!ok || leaves.size() < 8U) continue;

        // Classify ALL leaves: strictly pure ALL BoolGated OR ALL RawAnd (no external/observed passthroughs,
        // so discontinuous/observed/seeded byte chains stay scalar cleanly).
        struct TermEntry {
            std::string sel;
            std::string data;
            std::size_t stmtIdx = 0;
        };
        std::vector<TermEntry> terms;
        bool isBoolGated = false;
        bool isRawAnd = false;
        bool hasFrameRef = false;

        for (const auto& lf : leaves) {
            if (const auto itG = boolGates.find(lf); itG != boolGates.end() && isSingleUse(lf) && !claimed.contains(itG->second.stmtIdx)) {
                isBoolGated = true;
                dStmts.push_back(itG->second.stmtIdx);
                dVars.push_back(lf);
                if (itG->second.dataExpr.starts_with("frame.grh_locals_") ||
                    itG->second.condExpr.starts_with("frame.grh_locals_"))
                    hasFrameRef = true;
                terms.push_back(TermEntry{itG->second.condExpr, itG->second.dataExpr, itG->second.stmtIdx});
            } else if (const auto itA = rawAnds.find(lf); itA != rawAnds.end() && isSingleUse(lf) && !claimed.contains(itA->second.stmtIdx)) {
                isRawAnd = true;
                dStmts.push_back(itA->second.stmtIdx);
                dVars.push_back(lf);
                if (itA->second.a.starts_with("frame.grh_locals_") ||
                    itA->second.b.starts_with("frame.grh_locals_"))
                    hasFrameRef = true;
                terms.push_back(TermEntry{itA->second.a, itA->second.b, itA->second.stmtIdx});
            } else {
                ok = false;
                break;
            }
        }
        if (!ok || (isBoolGated && isRawAnd) || terms.size() < 8U) continue;

        // Scope P13E-4a strictly to its intended targets:
        // (a) trees referencing `frame.grh_locals_*` (which P82E-1 skips), OR
        // (b) 8..15-term trees (which P82E-1 skips because its minimum is 16)!
        if (!hasFrameRef && terms.size() >= 16U) continue;

        // Verify ZERO intervening writes to each term's operands in `(term.stmtIdx, rootStmt)`!
        // (Note: a per-term `bool cond_k` may legally be defined BEFORE `term.stmtIdx`!)
        bool cleanRange = true;
        auto checkExprCleanAfter = [&](const std::string& e, std::size_t afterStmt) -> bool {
            if (auto r = parseP13ArrayRef(e, /*allowFrame=*/true, /*allow2D=*/true)) {
                return !writeIdx.hasWriteInOpenRange(r->prefix, afterStmt, rootStmt);
            }
            if (isValidIdentSv(e)) {
                return !writeIdx.hasWriteInOpenRange(e, afterStmt, rootStmt);
            }
            return false;
        };
        for (const auto& tm : terms) {
            if (!checkExprCleanAfter(tm.sel, tm.stmtIdx) || !checkExprCleanAfter(tm.data, tm.stmtIdx)) {
                cleanRange = false;
                break;
            }
        }
        if (!cleanRange) continue;

        // Check contiguous 8-byte SWAR opportunity for `terms.size() == 8`!
        auto checkContigRange = [](const std::vector<TermEntry>& ts,
                                   std::size_t off, std::size_t len, bool takeFirst) -> std::optional<IndexedArrayRef> {
            const auto& e0 = takeFirst ? ts[off].sel : ts[off].data;
            auto r0 = parseP13ArrayRef(e0, /*allowFrame=*/true, /*allow2D=*/false);
            if (!r0) return std::nullopt;
            for (std::size_t k = 1; k < len; ++k) {
                const auto& ek = takeFirst ? ts[off + k].sel : ts[off + k].data;
                auto rk = parseP13ArrayRef(ek, /*allowFrame=*/true, /*allow2D=*/false);
                if (!rk || rk->prefix != r0->prefix || rk->index != r0->index + k) return std::nullopt;
            }
            return r0;
        };

        const std::size_t N = terms.size();
        const std::size_t fid = uid++;
        std::string rep;
        rep.reserve(1024 + N * 48);
        rep += "{\n";

        if (isRawAnd && N == 8U) {
            const auto cs = checkContigRange(terms, 0, 8, true);
            const auto cd = checkContigRange(terms, 0, 8, false);
            rep += "std::uint64_t sw_s = 0ULL, sw_d = 0ULL;\n";
            if (cs) {
                rep += "if constexpr (sizeof(" + terms[0].sel + ") == 1U) { __builtin_memcpy(&sw_s, &" +
                       cs->prefix + "[" + std::to_string(cs->index) + "], 8U); } else { const std::uint8_t sa[8] = {";
                for (std::size_t k = 0; k < 8; ++k) { if (k) rep += ","; rep += "static_cast<std::uint8_t>(" + terms[k].sel + ")"; }
                rep += "}; __builtin_memcpy(&sw_s, sa, 8U); }\n";
            } else {
                rep += "const std::uint8_t sa[8] = {";
                for (std::size_t k = 0; k < 8; ++k) { if (k) rep += ","; rep += "static_cast<std::uint8_t>(" + terms[k].sel + ")"; }
                rep += "}; __builtin_memcpy(&sw_s, sa, 8U);\n";
            }
            if (cd) {
                rep += "if constexpr (sizeof(" + terms[0].data + ") == 1U) { __builtin_memcpy(&sw_d, &" +
                       cd->prefix + "[" + std::to_string(cd->index) + "], 8U); } else { const std::uint8_t da[8] = {";
                for (std::size_t k = 0; k < 8; ++k) { if (k) rep += ","; rep += "static_cast<std::uint8_t>(" + terms[k].data + ")"; }
                rep += "}; __builtin_memcpy(&sw_d, da, 8U); }\n";
            } else {
                rep += "const std::uint8_t da[8] = {";
                for (std::size_t k = 0; k < 8; ++k) { if (k) rep += ","; rep += "static_cast<std::uint8_t>(" + terms[k].data + ")"; }
                rep += "}; __builtin_memcpy(&sw_d, da, 8U);\n";
            }
            rep += "std::uint64_t acc = sw_s & sw_d;\n";
            rep += "acc |= (acc >> 32U); acc |= (acc >> 16U); acc |= (acc >> 8U);\n";
            rep += "std::uint8_t res_" + std::to_string(fid) + " = static_cast<std::uint8_t>(acc);\n";
        } else {
            // True 16-byte SSE/VEX (`8 <= N <= 16`) or 32-byte AVX2/VEX (`N >= 17`) Dot-OR!
            const bool use32 = (N >= 17U);
            const std::size_t vecW = use32 ? 32U : 16U;
            rep += "using V = std::uint8_t __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            rep += "const V vz{};\n";
            rep += "V vacc{};\n";
            std::size_t off = 0;
            while (off < N) {
                const std::size_t cw = std::min(vecW, N - off);
                const auto cs = checkContigRange(terms, off, cw, true);
                const auto cd = checkContigRange(terms, off, cw, false);
                rep += "{\n";
                if (cs) {
                    rep += "V vs{}; if constexpr (sizeof(" + terms[off].sel + ") == 1U) { __builtin_memcpy(&vs, &" +
                           cs->prefix + "[" + std::to_string(cs->index) + "], " + std::to_string(cw) +
                           "U); } else { vs = V{";
                } else {
                    rep += "const V vs = {";
                }
                for (std::size_t lane = 0; lane < cw; ++lane) {
                    if (lane) rep += ",";
                    rep += "static_cast<std::uint8_t>(" + terms[off + lane].sel;
                    rep += isBoolGated ? " != 0)" : ")";
                }
                rep += cs ? "}; }\n" : "};\n";
                if (cd) {
                    rep += "V vd{}; if constexpr (sizeof(" + terms[off].data + ") == 1U) { __builtin_memcpy(&vd, &" +
                           cd->prefix + "[" + std::to_string(cd->index) + "], " + std::to_string(cw) +
                           "U); } else { vd = V{";
                    for (std::size_t k = 0; k < vecW; ++k) {
                        if (k) rep += ",";
                        rep += (k < cw) ? ("static_cast<std::uint8_t>(" + terms[off + k].data + ")") : "0U";
                    }
                    rep += "}; }\n";
                } else {
                    rep += "const V vd = {";
                    for (std::size_t k = 0; k < vecW; ++k) {
                        if (k) rep += ",";
                        rep += (k < cw) ? ("static_cast<std::uint8_t>(" + terms[off + k].data + ")") : "0U";
                    }
                    rep += "};\n";
                }
                if (isBoolGated) {
                    // Z3 E4.2 exact: `(vs != 0) ? 0xFF : 0x00` & `vd` == `(0 - uint32_t(bool(s))) & d`!
                    rep += "vacc |= (__builtin_bit_cast(V, vs != vz) & vd);\n";
                } else {
                    rep += "vacc |= (vs & vd);\n";
                }
                rep += "}\n";
                off += cw;
            }
            rep += "std::uint64_t w[" + std::to_string(vecW / 8U) + "];\n";
            rep += "__builtin_memcpy(w, &vacc, " + std::to_string(vecW) + "U);\n";
            rep += "std::uint64_t acc = w[0] | w[1]";
            if (use32) rep += " | w[2] | w[3]";
            rep += ";\n";
            rep += "acc |= (acc >> 32U); acc |= (acc >> 16U); acc |= (acc >> 8U);\n";
            rep += "std::uint8_t res_" + std::to_string(fid) + " = static_cast<std::uint8_t>(acc);\n";
        }

        rep += rootVar + " = res_" + std::to_string(fid) + ";\n";
        rep += "}\n";

        claimed.insert(rootStmt);
        for (std::size_t ds : dStmts) {
            claimed.insert(ds);
            stmts[ds].code.clear();
            stmts[ds].origin.reset();
        }
        for (const auto& dv : dVars) deadVarsAll.insert(dv);
        stmts[rootStmt].code = std::move(rep);
        ++stats.p13FrameDotOrTrees;
        stats.p13FrameDotOrTerms += N;
        anyChanged = true;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
        sweepDeadDecls(stmts, deadVarsAll);
    }
    return anyChanged;
}

// Convenience wrapper for per-function / per-arm P13 passes (P13E-3a, P13E-2, P13E-4a).
inline bool runP13NodePasses(std::vector<emit::ModelStatement>& stmts,
                             ArrayLoopOptStats& stats,
                             std::size_t& uid) {
    bool changed = false;
    if (runDecodeMultiMaskUnpackPass(stmts, stats, uid)) changed = true;
    if (runCamSimdPass(stmts, stats, uid)) changed = true;
    if (runFrameDotOrPass(stmts, stats, uid)) changed = true;
    return changed;
}

} // namespace wolvrix::lib::transform::progsynth::p13_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P13_WAVE_HPP
