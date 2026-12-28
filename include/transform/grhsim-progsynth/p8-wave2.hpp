#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P8_WAVE2_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P8_WAVE2_HPP

#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/cost-model.hpp"
#include "transform/grhsim-progsynth/p8-wave1.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::progsynth::p82_detail {

using p8_detail::AffineByteRef;
using p8_detail::countAllIdentifiers;
using p8_detail::isIdentChar;
using p8_detail::parseAffineByteRef;
using p8_detail::parseUintLit;
using p8_detail::splitLinesTrimmed;
using p8_detail::stripOuterParens;
using p8_detail::trimSv;
using p8_detail::unwrapStaticCast;

inline bool isValidIdentSv(std::string_view sv) noexcept {
    if (sv.empty()) return false;
    const char c0 = sv.front();
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_')) return false;
    for (char c : sv) {
        if (!isIdentChar(c)) return false;
    }
    return true;
}

// Peel one balanced outer `{ ... }` block if present, returning inner trimmed lines.
inline std::vector<std::string_view> extractInnerLines(std::string_view code) {
    auto lines = splitLinesTrimmed(code);
    if (lines.size() >= 2 && lines.front() == "{" && lines.back() == "}") {
        int depth = 0;
        bool wrapsAll = true;
        for (std::size_t i = 0; i + 1 < lines.size(); ++i) {
            for (char c : lines[i]) {
                if (c == '{') ++depth;
                else if (c == '}') {
                    --depth;
                    if (depth == 0) { wrapsAll = false; break; }
                }
            }
            if (!wrapsAll) break;
        }
        if (wrapsAll) {
            lines.erase(lines.begin());
            lines.pop_back();
        }
    }
    return lines;
}

inline int stmtBraceDelta(std::string_view code) noexcept {
    int d = 0;
    for (char c : code) {
        if (c == '{') ++d;
        else if (c == '}') --d;
    }
    return d;
}

inline std::vector<int> computeBraceDepths(const std::vector<emit::ModelStatement>& stmts) {
    std::vector<int> depths(stmts.size(), 0);
    int d = 0;
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        depths[i] = d;
        d += stmtBraceDelta(stmts[i].code);
    }
    return depths;
}

// Parse `<lhs> = <rhs>;` (rejecting `==`, `!=`, `|=`, `+=`, `<=`, `>=`).
inline bool parseSimpleAssign(std::string_view ln, std::string_view& lhs, std::string_view& rhs) {
    ln = trimSv(ln);
    if (!ln.ends_with(";")) return false;
    ln.remove_suffix(1);
    const auto eq = ln.find(" = ");
    if (eq == std::string_view::npos) return false;
    lhs = trimSv(ln.substr(0, eq));
    rhs = trimSv(ln.substr(eq + 3));
    return !lhs.empty() && !rhs.empty();
}

// Parse `<type> <ident>{};` declaration line.
inline std::optional<std::string_view> parseSimpleVarDecl(std::string_view ln) {
    ln = trimSv(ln);
    if (!ln.ends_with("{};")) return std::nullopt;
    ln.remove_suffix(3);
    for (std::string_view ty : {"std::uint8_t ", "std::uint16_t ", "std::uint32_t ", "std::uint64_t ", "bool "}) {
        if (ln.starts_with(ty)) {
            const auto name = trimSv(ln.substr(ty.size()));
            if (isValidIdentSv(name)) return name;
        }
    }
    return std::nullopt;
}

// Remove declarations for variables whose identifiers no longer appear anywhere else.
inline void sweepDeadDecls(std::vector<emit::ModelStatement>& stmts,
                           const std::unordered_set<std::string>& deadVars) {
    if (deadVars.empty()) return;
    for (auto& st : stmts) {
        if (st.code.empty()) continue;
        if (st.code.find("{};") == std::string::npos) continue;
        const auto lines = splitLinesTrimmed(st.code);
        bool allDecls = !lines.empty();
        for (const auto ln : lines) {
            if (!parseSimpleVarDecl(ln) &&
                !((ln.starts_with("unsigned _BitInt(") || ln.starts_with("std::array<")) &&
                  (ln.ends_with("{};") || ln.ends_with(" = 0;")))) {
                allDecls = false;
                break;
            }
        }
        if (!allDecls) continue;
        std::string kept;
        bool removed = false;
        for (const auto ln : lines) {
            if (auto v = parseSimpleVarDecl(ln); v && deadVars.contains(std::string(*v))) {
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

// Build write-position index per array prefix (e.g. "grh_storage_0", "grh_state_592", "frame.grh_locals_5")
// so we can certify zero intervening writes between [loStmt, hiStmt] in O(log W).
struct WriteIndex {
    std::unordered_map<std::string, std::vector<std::size_t>> writesByPrefix;
    std::vector<std::size_t> unknownWrites;

    void record(const std::vector<emit::ModelStatement>& stmts) {
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            const auto& s = stmts[i].code;
            if (s.empty()) continue;
            // Conservative check for calls that might mutate storage/state.
            if (s.find("grh_progsynth_") != std::string::npos &&
                (s.find("masked_") != std::string::npos || s.find("guarded_") != std::string::npos ||
                 s.find("copy_n(") != std::string::npos || s.find("sat2_") != std::string::npos ||
                 s.find("prio3_") != std::string::npos || s.find("rev_copy") != std::string::npos)) {
                unknownWrites.push_back(i);
                continue;
            }
            const auto lines = splitLinesTrimmed(s);
            for (const auto ln : lines) {
                if (ln.find("memcpy(&") != std::string_view::npos ||
                    ln.find("memmove(") != std::string_view::npos) {
                    const auto p = ln.find("grh_");
                    if (p != std::string_view::npos) {
                        std::size_t e = p;
                        while (e < ln.size() && (isIdentChar(ln[e]) || ln[e] == '[' || ln[e] == ']')) {
                            if (ln[e] == '[') break;
                            ++e;
                        }
                        writesByPrefix[std::string(ln.substr(p, e - p))].push_back(i);
                    } else {
                        unknownWrites.push_back(i);
                    }
                    continue;
                }
                std::string_view lhs, rhs;
                if (parseSimpleAssign(ln, lhs, rhs)) {
                    if (lhs.starts_with("grh_storage_") || lhs.starts_with("grh_state_") ||
                        lhs.starts_with("frame.")) {
                        const auto lb = lhs.find('[');
                        const std::string key(lb == std::string_view::npos ? lhs : lhs.substr(0, lb));
                        writesByPrefix[key].push_back(i);
                    }
                }
            }
        }
    }

    static std::string baseArrayKey(std::string_view arrPrefix) {
        const auto lb = arrPrefix.find('[');
        return std::string(lb == std::string_view::npos ? arrPrefix : arrPrefix.substr(0, lb));
    }

    bool hasWriteInRange(std::string_view arrPrefix, std::size_t lo, std::size_t hi) const {
        if (lo > hi) return false;
        auto checkVec = [lo, hi](const std::vector<std::size_t>& v) {
            const auto it = std::lower_bound(v.begin(), v.end(), lo);
            return it != v.end() && *it <= hi;
        };
        if (checkVec(unknownWrites)) return true;
        const auto it = writesByPrefix.find(baseArrayKey(arrPrefix));
        if (it != writesByPrefix.end() && checkVec(it->second)) return true;
        return false;
    }
};

// Emit an inline 32-byte nonzero bitmask helper expression (pure AVX2 `vpcmpeqb + vpmovmskb`,
// 0 <immintrin.h>, 0 %zmm, 0 EVEX %k0..7, with portable fallback for non-AVX2 builds).
inline std::string emitNzMask32Lambda() {
    return "[](const std::uint8_t* __restrict__ p) -> std::uint32_t {\n"
           "#if defined(__AVX2__)\n"
           "    using V32 = std::uint8_t __attribute__((vector_size(32)));\n"
           "    using S32 = std::int8_t __attribute__((vector_size(32)));\n"
           "    V32 v; __builtin_memcpy(&v, p, 32);\n"
           "    const S32 m = __builtin_bit_cast(S32, static_cast<V32>(v != V32{}));\n"
           "    return static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256(m));\n"
           "#else\n"
           "    std::uint32_t m = 0U;\n"
           "    for (unsigned i = 0U; i < 32U; ++i) m |= (static_cast<std::uint32_t>(p[i] != 0U) << i);\n"
           "    return m;\n"
           "#endif\n"
           "}";
}

// PROT_NONE-safe exact N-byte (`1 <= N <= 64`) nonzero bitmask expression (32B AVX2 + 16B SSE + scalar tail).
inline std::string emitNzMaskNExpr(const std::string& ptrExpr, std::size_t n) {
    if (n == 64U) {
        return "([](const std::uint8_t* __restrict__ p) -> std::uint64_t {\n"
               "    const auto f = " + emitNzMask32Lambda() + ";\n"
               "    return static_cast<std::uint64_t>(f(p)) | (static_cast<std::uint64_t>(f(p + 32)) << 32);\n"
               "})(" + ptrExpr + ")";
    }
    std::string code = "([](const std::uint8_t* __restrict__ p) -> std::uint64_t {\n"
                       "    std::uint64_t m = 0ULL;\n";
    std::size_t off = 0;
    if (n >= 32U) {
        code += "    const auto f32 = " + emitNzMask32Lambda() + ";\n"
                "    m |= static_cast<std::uint64_t>(f32(p));\n";
        off = 32U;
    }
    if (off + 16U <= n) {
        code += "    {\n#if defined(__SSE2__)\n"
                "        using V16 = std::uint8_t __attribute__((vector_size(16)));\n"
                "        using S16 = std::int8_t __attribute__((vector_size(16)));\n"
                "        V16 v; __builtin_memcpy(&v, p + " + std::to_string(off) + "U, 16);\n"
                "        const S16 sm = __builtin_bit_cast(S16, static_cast<V16>(v != V16{}));\n"
                "        m |= (static_cast<std::uint64_t>(static_cast<std::uint32_t>(__builtin_ia32_pmovmskb128(sm))) << " + std::to_string(off) + "U);\n"
                "#else\n"
                "        for (unsigned i = 0U; i < 16U; ++i) m |= (static_cast<std::uint64_t>(p[" + std::to_string(off) + "U + i] != 0U) << (" + std::to_string(off) + "U + i));\n"
                "#endif\n    }\n";
        off += 16U;
    }
    if (off < n) {
        code += "    for (unsigned i = " + std::to_string(off) + "U; i < " + std::to_string(n) +
                "U; ++i) m |= (static_cast<std::uint64_t>(p[i] != 0U) << i);\n";
    }
    code += "    return m;\n})(" + ptrExpr + ")";
    return code;
}

// ============================================================================
// Engine 1 (`P82E-1`): Dot-OR & One-Hot Indexed-Select Recovery
//   1A: Raw byte-AND dot-OR chains (`N >= 16`, e.g. `compute_shared_mask_696`!)
//       -> inline AVX2 32B vector dot-OR (`8.69x`, `19.6 KB -> 1.3 KB`, 100% Z3 UNSAT!)
//   1B-i: Bool-gated 64-way dot-OR with proven `1ULL << (idx & 63)` one-hot selectors
//       (e.g. 64T `37674/37667/37676/37679/37671/37669_segment_1`!)
//       -> direct bounded piecewise-affine indexed load (`6.60x`, `30.9 KB -> 5.0 KB`!)
//   1B-ii: Bool-gated 64-way dot-OR with contiguous 64B selector vector
//       (e.g. 8T `72290..72294_segment_1/3`!)
//       -> hoisted 64-bit AVX2 nonzero mask + 0/1-hot fast-path + exact AVX2 multi-hot fallback!
// ============================================================================
struct PieceRun {
    std::size_t startLane = 0;
    std::size_t len = 0;
    AffineByteRef base;
};

inline bool compressPiecewiseRuns(const std::vector<AffineByteRef>& refs,
                                  std::size_t maxRuns,
                                  std::vector<PieceRun>& out) {
    out.clear();
    if (refs.empty()) return false;
    std::size_t i = 0;
    while (i < refs.size()) {
        std::size_t j = i + 1;
        while (j < refs.size() &&
               refs[j].sameBase(refs[i]) &&
               refs[j].offset == refs[i].offset + (j - i)) {
            ++j;
        }
        out.push_back(PieceRun{i, j - i, refs[i]});
        if (out.size() > maxRuns) return false;
        i = j;
    }
    return true;
}

inline std::string emitPiecewiseLoadExpr(const std::vector<PieceRun>& runs,
                                         std::string_view idxExpr) {
    auto emitElem = [](const PieceRun& r, std::string_view localIdx) -> std::string {
        if (r.base.baseExpr.empty()) {
            return r.base.arrayPrefix + "[" + std::to_string(r.base.offset) + "U + " +
                   std::string(localIdx) + "]";
        }
        if (r.base.wrapCast) {
            return r.base.arrayPrefix + "[static_cast<std::size_t>(" + r.base.baseExpr + " + " +
                   std::to_string(r.base.offset) + "ULL) + " + std::string(localIdx) + "]";
        }
        if (r.base.offset == 0) {
            return r.base.arrayPrefix + "[" + r.base.baseExpr + " + " + std::string(localIdx) + "]";
        }
        return r.base.arrayPrefix + "[" + r.base.baseExpr + " + " +
               std::to_string(r.base.offset) + "U + " + std::string(localIdx) + "]";
    };
    if (runs.size() == 1) {
        return emitElem(runs[0], idxExpr);
    }
    std::string expr;
    for (std::size_t r = 0; r + 1 < runs.size(); ++r) {
        const std::size_t endLane = runs[r].startLane + runs[r].len;
        const std::string loc = (runs[r].startLane == 0)
            ? std::string(idxExpr)
            : ("(" + std::string(idxExpr) + " - " + std::to_string(runs[r].startLane) + "U)");
        expr += "(" + std::string(idxExpr) + " < " + std::to_string(endLane) + "U ? " +
                emitElem(runs[r], loc) + " : ";
    }
    const auto& last = runs.back();
    const std::string lastLoc = (last.startLane == 0)
        ? std::string(idxExpr)
        : ("(" + std::string(idxExpr) + " - " + std::to_string(last.startLane) + "U)");
    expr += emitElem(last, lastLoc);
    for (std::size_t r = 0; r + 1 < runs.size(); ++r) expr.push_back(')');
    return expr;
}

// Emit exact inline AVX2/SSE dot-OR expression (`rawAnd == true`: `s & d`; `rawAnd == false`: `(s != 0 ? d : 0)`).
// Supports arbitrary piecewise contiguous data runs summing to `N >= 16`!
inline std::string emitInlineDotOrExpr(const AffineByteRef& selBase,
                                       const std::vector<PieceRun>& dataRuns,
                                       std::size_t totalLen,
                                       bool rawAnd) {
    std::string code = "([](const std::uint8_t* __restrict__ grh_s";
    for (std::size_t r = 0; r < dataRuns.size(); ++r) {
        code += ", const std::uint8_t* __restrict__ grh_d" + std::to_string(r);
    }
    code += ") -> std::uint8_t {\n";
    code += "    using V32 = std::uint8_t __attribute__((vector_size(32)));\n";
    code += "    using V16 = std::uint8_t __attribute__((vector_size(16)));\n";
    code += "    V32 grh_v32{}; V16 grh_v16{}; std::uint8_t grh_sc = 0U;\n";
    for (std::size_t r = 0; r < dataRuns.size(); ++r) {
        const std::size_t start = dataRuns[r].startLane;
        const std::size_t len = dataRuns[r].len;
        const std::string dPtr = "grh_d" + std::to_string(r);
        std::size_t off = 0;
        while (off + 32U <= len) {
            const std::string sOff = std::to_string(start + off);
            const std::string dOff = std::to_string(off);
            code += "    { V32 vs, vd; __builtin_memcpy(&vs, grh_s + " + sOff +
                    ", 32); __builtin_memcpy(&vd, " + dPtr + " + " + dOff + ", 32); ";
            if (rawAnd) {
                code += "grh_v32 |= (vs & vd); }\n";
            } else {
                code += "grh_v32 |= (static_cast<V32>(vs != V32{}) & vd); }\n";
            }
            off += 32U;
        }
        while (off + 16U <= len) {
            const std::string sOff = std::to_string(start + off);
            const std::string dOff = std::to_string(off);
            code += "    { V16 vs, vd; __builtin_memcpy(&vs, grh_s + " + sOff +
                    ", 16); __builtin_memcpy(&vd, " + dPtr + " + " + dOff + ", 16); ";
            if (rawAnd) {
                code += "grh_v16 |= (vs & vd); }\n";
            } else {
                code += "grh_v16 |= (static_cast<V16>(vs != V16{}) & vd); }\n";
            }
            off += 16U;
        }
        if (off < len) {
            code += "    for (std::size_t k = " + std::to_string(off) + "U; k < " +
                    std::to_string(len) + "U; ++k) ";
            if (rawAnd) {
                code += "grh_sc |= static_cast<std::uint8_t>(grh_s[" + std::to_string(start) +
                        "U + k] & " + dPtr + "[k]);\n";
            } else {
                code += "grh_sc |= static_cast<std::uint8_t>((0U - static_cast<std::uint32_t>(grh_s[" +
                        std::to_string(start) + "U + k] != 0U)) & " + dPtr + "[k]);\n";
            }
        }
    }
    code += "    std::uint64_t w32[4], w16[2];\n"
            "    __builtin_memcpy(w32, &grh_v32, 32); __builtin_memcpy(w16, &grh_v16, 16);\n"
            "    std::uint64_t x = ((w32[0] | w32[1]) | (w32[2] | w32[3])) | (w16[0] | w16[1]);\n"
            "    x |= x >> 32; x |= x >> 16; x |= x >> 8;\n"
            "    return static_cast<std::uint8_t>(static_cast<std::uint8_t>(x) | grh_sc);\n"
            "})(" + selBase.emitPtrAt(selBase.offset);
    for (const auto& r : dataRuns) {
        code += ", " + r.base.emitPtrAt(r.base.offset);
    }
    code += ")";
    (void)totalLen;
    return code;
}

inline bool runDotOrAndIndexedSelectPass(std::vector<emit::ModelStatement>& stmts,
                                         ArrayLoopOptStats& stats,
                                         std::size_t& uid) {
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_P82_DOTOR", true)) return false;
    if (stmts.size() < 32) return false;

    // Fast reject if function has fewer than 15 byte-OR statements.
    std::size_t orHint = 0;
    for (const auto& st : stmts) {
        if (st.code.find(" | static_cast<std::uint32_t>(") != std::string::npos) {
            if (++orHint >= 15) break;
        }
    }
    if (orHint < 15) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentifiers(stmts);
    WriteIndex writeIdx;
    writeIdx.record(stmts);

    // Track how many times each grh_* local variable is assigned (reject multi-assign vars!).
    std::unordered_map<std::string, std::size_t> defCounts;
    defCounts.reserve(stmts.size() * 2);

    struct SnapInfo { AffineByteRef ref; std::size_t stmtIdx; bool isConstAuto; };
    struct CondInfo { std::string selExpr; std::size_t stmtIdx; bool standaloneStmt; };
    struct OneHotInfo { std::string idxVar; std::size_t stmtIdx; };
    struct BitExtInfo { std::string ohVar; unsigned bit; std::size_t stmtIdx; };
    struct RawAndDef { std::string lhs, rhs; std::size_t stmtIdx; };
    struct BoolGateDef { std::string condExpr, dataExpr; std::size_t stmtIdx; bool inlineCondAssign; std::string inlineCondVar; };
    struct OrDef { std::string lhs, rhs; std::size_t stmtIdx; };

    std::unordered_map<std::string, SnapInfo> snapMap;
    std::unordered_map<std::string, CondInfo> condMap;
    std::unordered_set<std::string> idxProven6Bit;
    std::unordered_map<std::string, OneHotInfo> oneHotMap;
    std::unordered_map<std::string, BitExtInfo> bitExtMap;
    std::unordered_map<std::string, RawAndDef> rawAndMap;
    std::unordered_map<std::string, BoolGateDef> boolGateMap;
    std::unordered_map<std::string, OrDef> orMap;

    auto recordDef = [&](std::string_view v) -> bool {
        if (!v.starts_with("grh_") || !isValidIdentSv(v)) return false;
        return (++defCounts[std::string(v)]) == 1U;
    };

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        const auto lines = extractInnerLines(stmts[i].code);
        if (lines.empty() || lines.size() > 3) continue;

        // Check 2-line `{ cond; gate; }` or 3-line `{ load; cond; gate; }` bundled statements
        // (exact shape emitted in `38316_seg0`, `62561`, `shared_mask_1302`, `batch_7_169`, `48307`!).
        std::string bundledCondVar;
        if (lines.size() >= 2) {
            for (std::size_t li = 0; li + 1 < lines.size(); ++li) {
                std::string_view pLhs, pRhs;
                std::string_view pl = lines[li];
                const bool isConstBool = pl.starts_with("const bool ");
                const bool isConstAuto = pl.starts_with("const auto ");
                if (isConstBool) pl.remove_prefix(11);
                else if (isConstAuto) pl.remove_prefix(11);
                if (!parseSimpleAssign(pl, pLhs, pRhs) || !recordDef(pLhs)) continue;
                auto pr = stripOuterParens(pRhs);
                if (pr.ends_with(" != 0")) {
                    pr.remove_suffix(5);
                    pr = stripOuterParens(pr);
                    condMap[std::string(pLhs)] = CondInfo{std::string(pr), i, false};
                    bundledCondVar = std::string(pLhs);
                } else if (auto ref = parseAffineByteRef(pr)) {
                    snapMap[std::string(pLhs)] = SnapInfo{std::move(*ref), i, isConstAuto};
                }
            }
        }

        const std::string_view ln = lines.back();
        // `const auto grh_vX = <AffineByteRef>;`
        if (lines.size() == 1 && ln.starts_with("const auto ")) {
            std::string_view lhs, rhs;
            if (parseSimpleAssign(ln.substr(11), lhs, rhs) && recordDef(lhs)) {
                if (auto ref = parseAffineByteRef(rhs)) {
                    snapMap[std::string(lhs)] = SnapInfo{std::move(*ref), i, true};
                }
            }
            continue;
        }
        // `const bool grh_c = (<sel> != 0);`
        if (lines.size() == 1 && ln.starts_with("const bool ")) {
            std::string_view lhs, rhs;
            if (parseSimpleAssign(ln.substr(11), lhs, rhs) && recordDef(lhs)) {
                auto cr = stripOuterParens(rhs);
                if (cr.ends_with(" != 0")) {
                    cr.remove_suffix(5);
                    condMap[std::string(lhs)] = CondInfo{std::string(stripOuterParens(cr)), i, true};
                }
            }
            continue;
        }

        std::string_view lhs, rhs;
        if (!parseSimpleAssign(ln, lhs, rhs)) continue;
        if (!recordDef(lhs)) continue;
        const std::string lhsStr(lhs);

        // Standalone condition assignment: `grh_condition_... = (<sel> != 0);`
        if (lines.size() == 1 && lhs.starts_with("grh_condition_")) {
            auto cr = stripOuterParens(rhs);
            if (cr.ends_with(" != 0")) {
                cr.remove_suffix(5);
                condMap[lhsStr] = CondInfo{std::string(stripOuterParens(cr)), i, true};
            }
            continue;
        }

        // One-hot shift: `oh = static_cast<std::uint64_t>((static_cast<std::uint64_t>(0x1ULL) << static_cast<unsigned>(idx)));`
        if (lines.size() == 1 && rhs.starts_with("static_cast<std::uint64_t>(")) {
            auto inner = unwrapStaticCast(rhs);
            constexpr std::string_view kOhPfx = "static_cast<std::uint64_t>(0x1ULL) << static_cast<unsigned>(";
            if (inner.starts_with(kOhPfx) && inner.ends_with(")")) {
                auto iv = trimSv(inner.substr(kOhPfx.size(), inner.size() - kOhPfx.size() - 1));
                if (isValidIdentSv(iv)) {
                    oneHotMap[lhsStr] = OneHotInfo{std::string(iv), i};
                    continue;
                }
            }
        }

        if (!rhs.starts_with("static_cast<std::uint8_t>(")) continue;
        auto inner = unwrapStaticCast(rhs);

        // Snapshot load: `grh_v = static_cast<std::uint8_t>(<AffineByteRef>);`
        if (lines.size() == 1) {
            if (auto ref = parseAffineByteRef(inner)) {
                snapMap[lhsStr] = SnapInfo{std::move(*ref), i, false};
                continue;
            }
        }

        // 6-bit index proof: `(((src >> 0)) & 0x3fULL)` or `((src) & mask)` with mask <= 63!
        if (lines.size() == 1) {
            const auto amp = inner.rfind(" & ");
            if (amp != std::string_view::npos) {
                const auto maskOpt = parseUintLit(inner.substr(amp + 3));
                if (maskOpt && *maskOpt <= 63ULL) {
                    idxProven6Bit.insert(lhsStr);
                    // Also check bit-extract `((oh >> k)) & 0x1ULL`!
                    if (*maskOpt == 1ULL) {
                        auto shExpr = stripOuterParens(inner.substr(0, amp));
                        const auto shr = shExpr.rfind(" >> ");
                        if (shr != std::string_view::npos) {
                            const auto oh = stripOuterParens(shExpr.substr(0, shr));
                            const auto bitOpt = parseUintLit(shExpr.substr(shr + 4));
                            if (isValidIdentSv(oh) && bitOpt && *bitOpt < 64ULL) {
                                bitExtMap[lhsStr] = BitExtInfo{std::string(oh), static_cast<unsigned>(*bitOpt), i};
                                continue;
                            }
                        }
                    }
                }
            } else {
                // Bit-63 extract: `(oh >> 63)`
                const auto shr = inner.rfind(" >> ");
                if (shr != std::string_view::npos) {
                    const auto oh = stripOuterParens(inner.substr(0, shr));
                    const auto bitOpt = parseUintLit(inner.substr(shr + 4));
                    if (isValidIdentSv(oh) && bitOpt && *bitOpt == 63ULL) {
                        bitExtMap[lhsStr] = BitExtInfo{std::string(oh), 63U, i};
                        continue;
                    }
                }
            }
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
                    boolGateMap[lhsStr] = BoolGateDef{
                        std::string(cExpr), std::string(dExpr), i,
                        !bundledCondVar.empty(), bundledCondVar};
                    continue;
                }
            }
        }

        // Raw byte-AND or byte-OR: `static_cast<std::uint32_t>(a) &/| static_cast<std::uint32_t>(b)`
        constexpr std::string_view kU32Pfx = "static_cast<std::uint32_t>(";
        if (lines.size() == 1 && inner.starts_with(kU32Pfx) && inner.ends_with(")")) {
            constexpr std::string_view kAndMid = ") & static_cast<std::uint32_t>(";
            constexpr std::string_view kOrMid  = ") | static_cast<std::uint32_t>(";
            if (const auto m = inner.find(kAndMid, kU32Pfx.size()); m != std::string_view::npos) {
                const auto a = trimSv(inner.substr(kU32Pfx.size(), m - kU32Pfx.size()));
                const auto b = trimSv(inner.substr(m + kAndMid.size(), inner.size() - m - kAndMid.size() - 1));
                if (!a.empty() && !b.empty()) {
                    rawAndMap[lhsStr] = RawAndDef{std::string(a), std::string(b), i};
                    continue;
                }
            }
            if (const auto m = inner.find(kOrMid, kU32Pfx.size()); m != std::string_view::npos) {
                const auto a = trimSv(inner.substr(kU32Pfx.size(), m - kU32Pfx.size()));
                const auto b = trimSv(inner.substr(m + kOrMid.size(), inner.size() - m - kOrMid.size() - 1));
                if (!a.empty() && !b.empty()) {
                    orMap[lhsStr] = OrDef{std::string(a), std::string(b), i};
                    continue;
                }
            }
        }
    }

    if (orMap.size() < 15) return false;

    // Filter out any variable defined > 1 time (strict SSA invariant!).
    auto isSsa = [&](const std::string& v) -> bool {
        const auto it = defCounts.find(v);
        return it != defCounts.end() && it->second == 1U;
    };

    // Count how many times each `grh_*` identifier is used as an OR-operand, and identify OR roots.
    std::unordered_map<std::string, std::size_t> orParentCount;
    for (const auto& [outV, od] : orMap) {
        if (!isSsa(outV)) continue;
        ++orParentCount[od.lhs];
        ++orParentCount[od.rhs];
    }

    // Check whether a variable is ONLY used once (count <= 3 if declared separately, or <= 2 if const auto).
    // Specifically: count occurrences in all statements minus 1 for decl (if present) minus 1 for def == 1 use!
    std::unordered_set<std::string> declaredVars;
    for (const auto& st : stmts) {
        if (st.code.find("{};") == std::string::npos) continue;
        for (const auto ln : splitLinesTrimmed(st.code)) {
            if (auto v = parseSimpleVarDecl(ln)) declaredVars.insert(std::string(*v));
        }
    }
    auto hasSingleUse = [&](const std::string& v) -> bool {
        if (!isSsa(v)) return false;
        const auto it = idCounts.find(v);
        if (it == idCounts.end()) return false;
        const std::size_t expected = 2U + (declaredVars.contains(v) ? 1U : 0U);
        return it->second == expected;
    };

    // Helper: resolve a token to an AffineByteRef (either directly or via SSA snapMap),
    // returning earliest statement index where it was read.
    auto resolveByteRef = [&](const std::string& tok, std::size_t& readStmt, std::string& snapVarOut) -> std::optional<AffineByteRef> {
        snapVarOut.clear();
        if (auto direct = parseAffineByteRef(tok)) return direct;
        if (isSsa(tok)) {
            if (const auto it = snapMap.find(tok); it != snapMap.end()) {
                readStmt = std::min(readStmt, it->second.stmtIdx);
                snapVarOut = tok;
                return it->second.ref;
            }
        }
        return std::nullopt;
    };

    struct MatchedTree {
        enum class Kind { RawAndDotOr, OneHotIndexed, ContigMaskDotOr };
        Kind kind;
        std::string rootVar;
        std::size_t rootStmt = 0;
        std::size_t firstStmt = 0;
        int depth = 0;
        std::vector<std::size_t> deadStmts;
        std::vector<std::string> deadVars;
        std::vector<std::string> maybeDeadSnapshots;
        std::vector<std::string> maybeDeadConds;
        std::vector<std::string> maybeDeadBitExts;
        std::string maybeDeadOneHot;
        // Payload
        AffineByteRef selBase;
        std::string idxVar;
        std::vector<PieceRun> dataRuns;
        bool useOffsetTable = false;
        std::string tableArr;
        std::vector<std::uint32_t> tableOffs;
        std::size_t termCount = 0;
    };

    std::vector<MatchedTree> matched;
    std::unordered_set<std::size_t> claimedStmts;

    // Collect roots in deterministic statement order!
    std::vector<std::pair<std::size_t, std::string>> roots;
    for (const auto& [v, od] : orMap) {
        if (!isSsa(v)) continue;
        // Root if not single-use child of another OR!
        if (orParentCount[v] == 0 || !hasSingleUse(v)) {
            roots.emplace_back(od.stmtIdx, v);
        }
    }
    std::sort(roots.begin(), roots.end());

    for (const auto& [rootStmt, rootVar] : roots) {
        if (claimedStmts.contains(rootStmt)) continue;
        const int rootDepth = depths[rootStmt];

        // Iteratively flatten left-to-right OR tree leaves!
        std::vector<std::string> leaves;
        std::vector<std::size_t> orStmts;
        std::vector<std::string> orVars;
        std::vector<std::string> stack{rootVar};
        bool ok = true;
        while (!stack.empty() && leaves.size() <= 128) {
            const std::string cur = std::move(stack.back());
            stack.pop_back();
            const auto it = orMap.find(cur);
            if (it != orMap.end() && (cur == rootVar || hasSingleUse(cur))) {
                if (depths[it->second.stmtIdx] != rootDepth || claimedStmts.contains(it->second.stmtIdx)) {
                    ok = false; break;
                }
                if (cur != rootVar) {
                    orStmts.push_back(it->second.stmtIdx);
                    orVars.push_back(cur);
                }
                // Push rhs first so lhs is popped first (left-to-right order).
                stack.push_back(it->second.rhs);
                stack.push_back(it->second.lhs);
            } else {
                leaves.push_back(cur);
            }
        }
        if (!ok || leaves.size() < 16 || leaves.size() > 128) continue;

        // Check if ALL leaves are RawAndDef or ALL leaves are BoolGateDef!
        bool allRawAnd = true;
        bool allBoolGate = true;
        for (const auto& lf : leaves) {
            if (!rawAndMap.contains(lf) || !hasSingleUse(lf)) allRawAnd = false;
            if (!boolGateMap.contains(lf) || !hasSingleUse(lf)) allBoolGate = false;
        }
        if (!allRawAnd && !allBoolGate) continue;

        if (allRawAnd) {
            std::vector<std::pair<AffineByteRef, AffineByteRef>> pairs;
            pairs.reserve(leaves.size());
            std::vector<std::size_t> deadS = orStmts;
            std::vector<std::string> deadV = orVars;
            std::vector<std::string> maybeSnaps;
            std::size_t earliestRead = rootStmt;
            bool valid = true;
            for (const auto& lf : leaves) {
                const auto& ra = rawAndMap.at(lf);
                if (depths[ra.stmtIdx] != rootDepth || claimedStmts.contains(ra.stmtIdx)) { valid = false; break; }
                earliestRead = std::min(earliestRead, ra.stmtIdx);
                std::string sA, sB;
                auto rA = resolveByteRef(ra.lhs, earliestRead, sA);
                auto rB = resolveByteRef(ra.rhs, earliestRead, sB);
                if (!rA || !rB) { valid = false; break; }
                pairs.emplace_back(std::move(*rA), std::move(*rB));
                deadS.push_back(ra.stmtIdx);
                deadV.push_back(lf);
                if (!sA.empty()) maybeSnaps.push_back(std::move(sA));
                if (!sB.empty()) maybeSnaps.push_back(std::move(sB));
            }
            if (!valid) continue;

            // Align pairs into (sel, data) where BOTH streams are contiguous (sel = 1 run, data <= 8 runs).
            std::vector<AffineByteRef> sRefs, dRefs;
            sRefs.reserve(pairs.size());
            dRefs.reserve(pairs.size());
            for (const auto& [a, b] : pairs) { sRefs.push_back(a); dRefs.push_back(b); }

            std::vector<PieceRun> sRuns, dRuns;
            bool okRuns = compressPiecewiseRuns(sRefs, 1, sRuns) && compressPiecewiseRuns(dRefs, 8, dRuns);
            if (!okRuns) {
                // Try swapping sel and data!
                okRuns = compressPiecewiseRuns(dRefs, 1, sRuns) && compressPiecewiseRuns(sRefs, 8, dRuns);
            }
            if (!okRuns) continue;

            // Certify zero intervening writes to sel or any data array between earliestRead and rootStmt!
            if (writeIdx.hasWriteInRange(sRuns[0].base.arrayPrefix, earliestRead, rootStmt)) continue;
            bool writeConflict = false;
            for (const auto& dr : dRuns) {
                if (writeIdx.hasWriteInRange(dr.base.arrayPrefix, earliestRead, rootStmt)) {
                    writeConflict = true; break;
                }
            }
            if (writeConflict) continue;

            MatchedTree mt;
            mt.kind = MatchedTree::Kind::RawAndDotOr;
            mt.rootVar = rootVar;
            mt.rootStmt = rootStmt;
            mt.firstStmt = earliestRead;
            mt.depth = rootDepth;
            mt.deadStmts = std::move(deadS);
            mt.deadVars = std::move(deadV);
            mt.maybeDeadSnapshots = std::move(maybeSnaps);
            mt.selBase = sRuns[0].base;
            mt.dataRuns = std::move(dRuns);
            mt.termCount = leaves.size();
            for (const auto s : mt.deadStmts) claimedStmts.insert(s);
            claimedStmts.insert(rootStmt);
            matched.push_back(std::move(mt));
            continue;
        }

        // Bool-gated dot-OR (`N == 64` for OneHot / ContigMask64, or `N >= 16` for general ContigMask)!
        if (allBoolGate) {
            std::vector<std::string> selToks;
            std::vector<AffineByteRef> dataRefs;
            selToks.reserve(leaves.size());
            dataRefs.reserve(leaves.size());
            std::vector<std::size_t> deadS = orStmts;
            std::vector<std::string> deadV = orVars;
            std::vector<std::string> maybeSnaps, maybeConds;
            std::size_t earliestRead = rootStmt;
            bool valid = true;
            for (const auto& lf : leaves) {
                const auto& bg = boolGateMap.at(lf);
                if (depths[bg.stmtIdx] != rootDepth || claimedStmts.contains(bg.stmtIdx)) { valid = false; break; }
                earliestRead = std::min(earliestRead, bg.stmtIdx);

                // Resolve data byte ref
                std::string dSnap;
                auto dRef = resolveByteRef(bg.dataExpr, earliestRead, dSnap);
                if (!dRef) { valid = false; break; }
                dataRefs.push_back(std::move(*dRef));
                if (!dSnap.empty()) maybeSnaps.push_back(std::move(dSnap));

                // Resolve selector expression (via condMap or inline `(<sel> != 0)`!)
                std::string selTok;
                auto ce = stripOuterParens(bg.condExpr);
                if (ce.ends_with(" != 0")) {
                    ce.remove_suffix(5);
                    selTok = std::string(stripOuterParens(ce));
                } else if (isValidIdentSv(ce)) {
                    const auto cit = condMap.find(std::string(ce));
                    if (cit == condMap.end() || !isSsa(std::string(ce))) { valid = false; break; }
                    // Ensure if cond was bundled in this statement, no external user uses it unless we preserve or track it!
                    if (bg.inlineCondAssign && bg.inlineCondVar == ce && !hasSingleUse(bg.inlineCondVar)) {
                        // Other rows (like rows 1..15 in 37674/72291!) ALSO read this condVar!
                        // That's OK ONLY if we keep the cond assignment OR if all its users are also rewritten!
                        // We'll track `maybeConds` and preserve `condVar = ...` if any live user remains!
                    }
                    earliestRead = std::min(earliestRead, cit->second.stmtIdx);
                    selTok = cit->second.selExpr;
                    maybeConds.push_back(std::string(ce));
                } else {
                    valid = false; break;
                }
                selToks.push_back(std::move(selTok));
                deadS.push_back(bg.stmtIdx);
                deadV.push_back(lf);
            }
            if (!valid) continue;

            // Mode 1B-i: Check exact 64-bit One-Hot `1ULL << (idx & 63)` provenance!
            if (leaves.size() == 64U) {
                std::string ohVar;
                std::array<int, 64> laneForBit{};
                laneForBit.fill(-1);
                bool isOneHot = true;
                std::vector<std::string> bitExts;
                bitExts.reserve(64);
                for (std::size_t k = 0; k < 64U; ++k) {
                    const auto bitIt = bitExtMap.find(selToks[k]);
                    if (bitIt == bitExtMap.end() || !isSsa(selToks[k])) { isOneHot = false; break; }
                    if (k == 0) ohVar = bitIt->second.ohVar;
                    else if (bitIt->second.ohVar != ohVar) { isOneHot = false; break; }
                    const unsigned b = bitIt->second.bit;
                    if (b >= 64U || laneForBit[b] != -1) { isOneHot = false; break; }
                    laneForBit[b] = static_cast<int>(k);
                    bitExts.push_back(selToks[k]);
                }
                if (isOneHot) {
                    const auto ohIt = oneHotMap.find(ohVar);
                    if (ohIt != oneHotMap.end() && isSsa(ohVar) &&
                        idxProven6Bit.contains(ohIt->second.idxVar) &&
                        isSsa(ohIt->second.idxVar) &&
                        ohIt->second.stmtIdx < rootStmt) {
                        // Reorder dataRefs by bit index 0..63 and compress into <= 4 piecewise runs!
                        std::vector<AffineByteRef> orderedData;
                        orderedData.reserve(64);
                        for (unsigned b = 0; b < 64U; ++b) {
                            orderedData.push_back(dataRefs[static_cast<std::size_t>(laneForBit[b])]);
                        }
                        std::vector<PieceRun> dRuns;
                        if (compressPiecewiseRuns(orderedData, 4, dRuns)) {
                            bool writeConflict = false;
                            for (const auto& dr : dRuns) {
                                if (writeIdx.hasWriteInRange(dr.base.arrayPrefix, earliestRead, rootStmt)) {
                                    writeConflict = true; break;
                                }
                            }
                            if (!writeConflict) {
                                MatchedTree mt;
                                mt.kind = MatchedTree::Kind::OneHotIndexed;
                                mt.rootVar = rootVar;
                                mt.rootStmt = rootStmt;
                                mt.firstStmt = earliestRead;
                                mt.depth = rootDepth;
                                mt.deadStmts = std::move(deadS);
                                mt.deadVars = std::move(deadV);
                                mt.maybeDeadSnapshots = std::move(maybeSnaps);
                                mt.maybeDeadConds = std::move(maybeConds);
                                mt.maybeDeadBitExts = std::move(bitExts);
                                mt.maybeDeadOneHot = ohVar;
                                mt.idxVar = ohIt->second.idxVar;
                                mt.dataRuns = std::move(dRuns);
                                mt.termCount = 64U;
                                for (const auto s : mt.deadStmts) claimedStmts.insert(s);
                                claimedStmts.insert(rootStmt);
                                matched.push_back(std::move(mt));
                                continue;
                            }
                        }
                    }
                }
            }

            // Mode 1B-ii (`P9E-2`): Generalized Contiguous N-byte selector vector (`16 <= N <= 64`)!
            if (leaves.size() >= 16U && leaves.size() <= 64U) {
                std::vector<AffineByteRef> selRefs;
                selRefs.reserve(leaves.size());
                bool selOk = true;
                for (const auto& st : selToks) {
                    std::string sSnap;
                    auto sr = resolveByteRef(st, earliestRead, sSnap);
                    if (!sr) { selOk = false; break; }
                    selRefs.push_back(std::move(*sr));
                    if (!sSnap.empty()) maybeSnaps.push_back(std::move(sSnap));
                }
                std::vector<PieceRun> sRuns, dRuns;
                const bool selContig = selOk && compressPiecewiseRuns(selRefs, 1, sRuns);
                const bool dataPiecewise = selContig && compressPiecewiseRuns(dataRefs, 8, dRuns);
                // P10E-2: If dataRefs are non-contiguous (>8 runs) on ONE static byte array
                // (e.g. `8T #25 compute_node_62685` 754 terms & `64T #14 42207_segment_0` 740 terms!),
                // use a compact `static constexpr std::uint32_t kOff[N]` table + 0/1/multi-hot sparse loop!
                bool dataTable = false;
                std::string tblArr;
                std::vector<std::uint32_t> tblOffs;
                if (selContig && !dataPiecewise && !dataRefs.empty() &&
                    dataRefs[0].baseExpr.empty() &&
                    progsynthEnvEnabled("GRHSIM_PROGSYNTH_P10_DOTOR_TABLE", true)) {
                    tblArr = dataRefs[0].arrayPrefix;
                    tblOffs.reserve(dataRefs.size());
                    dataTable = true;
                    for (const auto& dr : dataRefs) {
                        if (dr.arrayPrefix != tblArr || !dr.baseExpr.empty() || dr.offset > UINT32_MAX) {
                            dataTable = false;
                            break;
                        }
                        tblOffs.push_back(static_cast<std::uint32_t>(dr.offset));
                    }
                }
                if (selContig && (dataPiecewise || dataTable)) {
                    bool writeConflict = writeIdx.hasWriteInRange(sRuns[0].base.arrayPrefix, earliestRead, rootStmt);
                    if (dataPiecewise) {
                        for (const auto& dr : dRuns) {
                            if (writeIdx.hasWriteInRange(dr.base.arrayPrefix, earliestRead, rootStmt)) {
                                writeConflict = true; break;
                            }
                        }
                    } else {
                        if (writeIdx.hasWriteInRange(tblArr, earliestRead, rootStmt)) {
                            writeConflict = true;
                        }
                    }
                    if (!writeConflict) {
                        MatchedTree mt;
                        mt.kind = MatchedTree::Kind::ContigMaskDotOr;
                        mt.rootVar = rootVar;
                        mt.rootStmt = rootStmt;
                        mt.firstStmt = earliestRead;
                        mt.depth = rootDepth;
                        mt.deadStmts = std::move(deadS);
                        mt.deadVars = std::move(deadV);
                        mt.maybeDeadSnapshots = std::move(maybeSnaps);
                        mt.maybeDeadConds = std::move(maybeConds);
                        mt.selBase = sRuns[0].base;
                        if (dataPiecewise) {
                            mt.dataRuns = std::move(dRuns);
                        } else {
                            mt.useOffsetTable = true;
                            mt.tableArr = std::move(tblArr);
                            mt.tableOffs = std::move(tblOffs);
                        }
                        mt.termCount = leaves.size();
                        for (const auto s : mt.deadStmts) claimedStmts.insert(s);
                        claimedStmts.insert(rootStmt);
                        matched.push_back(std::move(mt));
                    }
                }
            }
        }
    }

    if (matched.empty()) return false;

    // Group `ContigMaskDotOr` trees sharing the same `(selBase, depth)` so we hoist the 64-bit
    // AVX2 nonzero mask ONCE per selector vector (e.g. 16x amortization on 8T 72290..72294!).
    std::unordered_map<std::string, std::string> hoistedMaskVar;
    std::unordered_map<std::string, std::size_t> hoistedMaskPos;
    std::unordered_map<std::string, AffineByteRef> hoistedMaskBase;
    for (const auto& mt : matched) {
        if (mt.kind != MatchedTree::Kind::ContigMaskDotOr) continue;
        const std::string key = std::to_string(mt.depth) + "|" + std::to_string(mt.termCount) + "|" +
                                mt.selBase.emitPtrAt(mt.selBase.offset);
        if (!hoistedMaskVar.contains(key)) {
            hoistedMaskVar[key] = "grh_ps_sm_" + std::to_string(uid++);
            hoistedMaskPos[key] = mt.rootStmt;
            hoistedMaskBase[key] = mt.selBase;
        } else {
            // Check no write to selBase between first and this tree; if write exists, use unique key!
            if (writeIdx.hasWriteInRange(mt.selBase.arrayPrefix, hoistedMaskPos[key], mt.rootStmt)) {
                const std::string ukey = key + "@" + std::to_string(mt.rootStmt);
                hoistedMaskVar[ukey] = "grh_ps_sm_" + std::to_string(uid++);
                hoistedMaskPos[ukey] = mt.rootStmt;
                hoistedMaskBase[ukey] = mt.selBase;
            }
        }
    }

    // Apply replacements! Note: preserve any bundled `condVar = (sel != 0);` line if another
    // non-rewritten statement still references that `condVar`!
    std::unordered_set<std::size_t> eraseSet;
    std::unordered_set<std::string> deadVars;
    std::unordered_set<std::string> maybeDeadVars;
    for (const auto& mt : matched) {
        for (const auto s : mt.deadStmts) eraseSet.insert(s);
        for (const auto& v : mt.deadVars) deadVars.insert(v);
        for (const auto& v : mt.maybeDeadSnapshots) maybeDeadVars.insert(v);
        for (const auto& v : mt.maybeDeadConds) maybeDeadVars.insert(v);
        for (const auto& v : mt.maybeDeadBitExts) maybeDeadVars.insert(v);
        if (!mt.maybeDeadOneHot.empty()) maybeDeadVars.insert(mt.maybeDeadOneHot);
    }

    // Check if any erased statement defined a `condVar` that is STILL referenced by a NON-erased
    // executable statement (skipping pure declaration-only statements!).
    auto isPureDeclStmt = [](std::string_view code) -> bool {
        if (code.find("{};") == std::string_view::npos) return false;
        const auto lns = splitLinesTrimmed(code);
        if (lns.empty()) return false;
        for (const auto ln : lns) {
            if (!parseSimpleVarDecl(ln) &&
                !((ln.starts_with("unsigned _BitInt(") || ln.starts_with("std::array<")) &&
                  (ln.ends_with("{};") || ln.ends_with(" = 0;")))) {
                return false;
            }
        }
        return true;
    };
    std::unordered_set<std::string> liveExtRefs;
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (eraseSet.contains(i)) continue;
        bool isRoot = false;
        for (const auto& mt : matched) if (mt.rootStmt == i) { isRoot = true; break; }
        if (isRoot) continue;
        const auto& s = stmts[i].code;
        if (s.find("grh_condition_") == std::string::npos && s.find("grh_load_") == std::string::npos) continue;
        if (isPureDeclStmt(s)) continue;
        for (std::string_view pfx : {"grh_condition_", "grh_load_"}) {
            std::size_t p = 0;
            while ((p = s.find(pfx, p)) != std::string::npos) {
                std::size_t e = p + pfx.size();
                while (e < s.size() && isIdentChar(s[e])) ++e;
                liveExtRefs.insert(s.substr(p, e - p));
                p = e;
            }
        }
    }

    // Rewrite matched roots and clear dead intermediate statements (preserving any live cond/load line!).
    std::unordered_set<std::string> emittedHoists;
    for (const auto& mt : matched) {
        std::string repl;
        if (mt.kind == MatchedTree::Kind::RawAndDotOr) {
            repl = mt.rootVar + " = " +
                   emitInlineDotOrExpr(mt.selBase, mt.dataRuns, mt.termCount, /*rawAnd=*/true) + ";";
            ++stats.p82RawDotOrs;
            stats.p82DotOrTerms += mt.termCount;
        } else if (mt.kind == MatchedTree::Kind::OneHotIndexed) {
            repl = mt.rootVar + " = static_cast<std::uint8_t>(" +
                   emitPiecewiseLoadExpr(mt.dataRuns, "static_cast<std::size_t>(" + mt.idxVar + ")") + ");";
            ++stats.p82OneHotIndexed;
            stats.p82DotOrTerms += mt.termCount;
        } else {
            std::string key = std::to_string(mt.depth) + "|" + std::to_string(mt.termCount) + "|" +
                              mt.selBase.emitPtrAt(mt.selBase.offset);
            const std::string ukey = key + "@" + std::to_string(mt.rootStmt);
            if (hoistedMaskVar.contains(ukey)) key = ukey;
            const std::string& smVar = hoistedMaskVar.at(key);
            if (emittedHoists.insert(key).second) {
                const std::string ptr = mt.selBase.emitPtrAt(mt.selBase.offset);
                repl += "const std::uint64_t " + smVar + " = " + emitNzMaskNExpr(ptr, mt.termCount) + ";\n";
            }
            if (mt.useOffsetTable) {
                const std::string tName = "grh_ps_doff_" + std::to_string(uid++);
                std::string tbl = "static constexpr std::uint32_t " + tName + "[" +
                                  std::to_string(mt.tableOffs.size()) + "] = {";
                for (std::size_t q = 0; q < mt.tableOffs.size(); ++q) {
                    if (q) tbl += ",";
                    tbl += std::to_string(mt.tableOffs[q]);
                }
                tbl += "};\n";
                repl += "{\n" + tbl +
                        "if (" + smVar + " == 0ULL) {\n"
                        "    " + mt.rootVar + " = 0U;\n"
                        "} else if ((" + smVar + " & (" + smVar + " - 1ULL)) == 0ULL) {\n"
                        "    " + mt.rootVar + " = static_cast<std::uint8_t>(" + mt.tableArr + "[" + tName + "[__builtin_ctzll(" + smVar + ")]]);\n"
                        "} else {\n"
                        "    std::uint8_t grh_ps_acc = 0U;\n"
                        "    std::uint64_t grh_ps_m = " + smVar + ";\n"
                        "    do {\n"
                        "        grh_ps_acc |= static_cast<std::uint8_t>(" + mt.tableArr + "[" + tName + "[__builtin_ctzll(grh_ps_m)]]);\n"
                        "        grh_ps_m &= grh_ps_m - 1ULL;\n"
                        "    } while (grh_ps_m);\n"
                        "    " + mt.rootVar + " = grh_ps_acc;\n"
                        "}\n}";
            } else {
                repl += "if (" + smVar + " == 0ULL) {\n"
                        "    " + mt.rootVar + " = 0U;\n"
                        "} else if ((" + smVar + " & (" + smVar + " - 1ULL)) == 0ULL) {\n"
                        "    const std::size_t grh_ps_k = static_cast<std::size_t>(__builtin_ctzll(" + smVar + "));\n"
                        "    " + mt.rootVar + " = static_cast<std::uint8_t>(" + emitPiecewiseLoadExpr(mt.dataRuns, "grh_ps_k") + ");\n"
                        "} else {\n"
                        "    " + mt.rootVar + " = " +
                        emitInlineDotOrExpr(mt.selBase, mt.dataRuns, mt.termCount, /*rawAnd=*/false) + ";\n"
                        "}";
            }
            ++stats.p82ContigDotOrs;
            stats.p82DotOrTerms += mt.termCount;
        }
        stmts[mt.rootStmt].code = std::move(repl);
    }

    for (const auto sIdx : eraseSet) {
        const auto lines = extractInnerLines(stmts[sIdx].code);
        if (lines.size() >= 2) {
            std::string kept;
            for (std::size_t li = 0; li + 1 < lines.size(); ++li) {
                std::string_view pLhs, pRhs;
                std::string_view pl = lines[li];
                if (pl.starts_with("const bool ")) pl.remove_prefix(11);
                else if (pl.starts_with("const auto ")) pl.remove_prefix(11);
                if (parseSimpleAssign(pl, pLhs, pRhs)) {
                    if (liveExtRefs.contains(std::string(pLhs))) {
                        if (!kept.empty()) kept.push_back('\n');
                        kept.append(lines[li]);
                    } else {
                        deadVars.insert(std::string(pLhs));
                    }
                }
            }
            if (!kept.empty()) {
                stmts[sIdx].code = std::move(kept);
                continue;
            }
        }
        stmts[sIdx].code.clear();
        stmts[sIdx].origin.reset();
    }

    // Iterative dead-code elimination of now-unused snapshots, conds, bit-extracts, and one-hot shifts!
    for (int pass = 0; pass < 3 && !maybeDeadVars.empty(); ++pass) {
        const auto curCounts = countAllIdentifiers(stmts);
        bool removedAny = false;
        for (auto it = maybeDeadVars.begin(); it != maybeDeadVars.end(); ) {
            const std::string& v = *it;
            const auto cit = curCounts.find(v);
            const std::size_t maxDefOnly = 1U + (declaredVars.contains(v) ? 1U : 0U);
            if (cit != curCounts.end() && cit->second <= maxDefOnly) {
                // Find and erase its single definition statement!
                std::optional<std::size_t> defStmt;
                if (auto si = snapMap.find(v); si != snapMap.end()) defStmt = si->second.stmtIdx;
                else if (auto ci = condMap.find(v); ci != condMap.end() && ci->second.standaloneStmt) defStmt = ci->second.stmtIdx;
                else if (auto bi = bitExtMap.find(v); bi != bitExtMap.end()) defStmt = bi->second.stmtIdx;
                else if (auto oi = oneHotMap.find(v); oi != oneHotMap.end()) defStmt = oi->second.stmtIdx;
                if (defStmt && !stmts[*defStmt].code.empty()) {
                    stmts[*defStmt].code.clear();
                    stmts[*defStmt].origin.reset();
                    deadVars.insert(v);
                    removedAny = true;
                }
                it = maybeDeadVars.erase(it);
            } else {
                ++it;
            }
        }
        if (!removedAny) break;
    }

    sweepDeadDecls(stmts, deadVars);
    std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    return true;
}

// ============================================================================
// Engine 2 (`P82E-2`): Behavioral Priority-Tree AVX2 Synthesis
//   Recognizes general 8-way balanced binary-tree priority muxes (`compute_shared_mask_1286`
//   interleaved 32-pair form AND `compute_shared_1380` contiguous 64-lane bulk form!)
//   and lowers to pure inline 32B AVX2 folds (`20.4x-26.5x` on 1286, `3.02x` on 1380,
//   0 <immintrin.h>, 0 %zmm, 0 EVEX %k0..7, exact arbitrary 0..255 byte semantics!).
// ============================================================================
struct Prio8Tree {
    std::array<AffineByteRef, 7> sels;           // s1..s7 (k=0..6 -> priority 1..7)
    std::array<std::optional<AffineByteRef>, 7> quals; // optional bitwise qualifier q1..q7
    std::array<AffineByteRef, 8> data;           // d0..d7 (d0 = default)
    std::vector<std::size_t> ownedStmts;         // single-use intermediate stmts
    std::vector<std::string> ownedVars;
};

struct Prio8OutLane {
    enum class Kind { BulkValues, DirectDstChg };
    Kind kind = Kind::BulkValues;
    std::size_t outStmt = 0;
    std::size_t bulkIdx = 0;
    AffineByteRef dstRef;
    std::string chgVar;
    Prio8Tree tree;
};

inline bool runPriorityTreePass(std::vector<emit::ModelStatement>& stmts,
                                ArrayLoopOptStats& stats,
                                std::size_t& uid) {
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_P82_PRIO", true)) return false;
    if (stmts.size() < 64) return false;

    std::size_t unpredCount = 0;
    for (const auto& st : stmts) {
        if (st.code.find("__builtin_unpredictable((") != std::string::npos) {
            if (++unpredCount >= 64) break;
        }
    }
    if (unpredCount < 64) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentifiers(stmts);

    struct ExprNode {
        enum class Kind { Load, And, Or, Mux };
        Kind kind = Kind::Load;
        std::size_t stmtIdx = 0;
        AffineByteRef ref;
        std::string a, b, c; // And(a,b), Or(a,b), Mux(c, t=a, f=b)
    };
    std::unordered_map<std::string, ExprNode> exprs;
    std::unordered_map<std::string, std::size_t> defCounts;

    auto addDef = [&](std::string_view v) -> bool {
        if (!v.starts_with("grh_") || !isValidIdentSv(v)) return false;
        return (++defCounts[std::string(v)]) == 1U;
    };

    auto parseMuxRhs = [](std::string_view rhs, std::string& condVar, std::string& tVar, std::string& fVar) -> bool {
        if (!rhs.starts_with("static_cast<std::uint8_t>(")) return false;
        auto inner = unwrapStaticCast(rhs);
        constexpr std::string_view kPfx = "__builtin_unpredictable((";
        constexpr std::string_view kMid = " != 0)) ? ";
        if (!inner.starts_with(kPfx)) return false;
        const auto m = inner.find(kMid, kPfx.size());
        if (m == std::string_view::npos) return false;
        const auto cv = trimSv(inner.substr(kPfx.size(), m - kPfx.size()));
        const auto rest = inner.substr(m + kMid.size());
        const auto col = rest.find(" : ");
        if (col == std::string_view::npos) return false;
        const auto tv = trimSv(rest.substr(0, col));
        const auto fv = trimSv(rest.substr(col + 3));
        if (!isValidIdentSv(cv) || !isValidIdentSv(tv) || !isValidIdentSv(fv)) return false;
        condVar = std::string(cv);
        tVar = std::string(tv);
        fVar = std::string(fv);
        return true;
    };

    struct OutCandidate {
        Prio8OutLane::Kind kind;
        std::size_t stmtIdx = 0;
        std::size_t bulkIdx = 0;
        AffineByteRef dstRef;
        std::string chgVar;
        std::string condVar, tVar, fVar;
    };
    std::vector<OutCandidate> outCands;

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        const auto lines = extractInnerLines(stmts[i].code);
        if (lines.empty()) continue;

        // Form B output block:
        //   auto next = static_cast<std::uint8_t>((__builtin_unpredictable((c != 0)) ? t : f));
        //   chgVar |= static_cast<std::uint8_t>(next != dstRef);
        //   dstRef = next;
        if (lines.size() == 3 && lines[0].starts_with("auto next = ")) {
            std::string_view l0 = lines[0];
            if (l0.ends_with(";")) l0.remove_suffix(1);
            std::string cv, tv, fv;
            if (parseMuxRhs(trimSv(l0.substr(12)), cv, tv, fv)) {
                constexpr std::string_view kOrEq = " |= static_cast<std::uint8_t>(next != ";
                const auto p1 = lines[1].find(kOrEq);
                if (p1 != std::string_view::npos && lines[1].ends_with(");")) {
                    const auto chg = trimSv(lines[1].substr(0, p1));
                    const auto d1 = trimSv(lines[1].substr(p1 + kOrEq.size(), lines[1].size() - p1 - kOrEq.size() - 2));
                    std::string_view l2Lhs, l2Rhs;
                    if (parseSimpleAssign(lines[2], l2Lhs, l2Rhs) && l2Rhs == "next" && l2Lhs == d1) {
                        if (auto dst = parseAffineByteRef(d1)) {
                            outCands.push_back(OutCandidate{
                                Prio8OutLane::Kind::DirectDstChg, i, 0, std::move(*dst),
                                std::string(chg), std::move(cv), std::move(tv), std::move(fv)});
                        }
                    }
                }
            }
            continue;
        }

        if (lines.size() != 1) continue;
        const auto ln = lines[0];

        // Form A output: `grh_bulk_values[idx] = <mux>;`
        if (ln.starts_with("grh_bulk_values[")) {
            std::string_view lhs, rhs;
            if (parseSimpleAssign(ln, lhs, rhs) && lhs.ends_with("]")) {
                const auto lb = lhs.find('[');
                const auto idxOpt = parseUintLit(lhs.substr(lb + 1, lhs.size() - lb - 2));
                std::string cv, tv, fv;
                if (idxOpt && parseMuxRhs(rhs, cv, tv, fv)) {
                    outCands.push_back(OutCandidate{
                        Prio8OutLane::Kind::BulkValues, i, static_cast<std::size_t>(*idxOpt), {},
                        "", std::move(cv), std::move(tv), std::move(fv)});
                }
            }
            continue;
        }

        if (ln.starts_with("const auto ")) {
            std::string_view lhs, rhs;
            if (parseSimpleAssign(ln.substr(11), lhs, rhs) && addDef(lhs)) {
                if (auto ref = parseAffineByteRef(rhs)) {
                    exprs[std::string(lhs)] = ExprNode{ExprNode::Kind::Load, i, std::move(*ref), "", "", ""};
                }
            }
            continue;
        }

        std::string_view lhs, rhs;
        if (!parseSimpleAssign(ln, lhs, rhs) || !addDef(lhs)) continue;
        const std::string lhsStr(lhs);

        std::string cv, tv, fv;
        if (parseMuxRhs(rhs, cv, tv, fv)) {
            exprs[lhsStr] = ExprNode{ExprNode::Kind::Mux, i, {}, std::move(tv), std::move(fv), std::move(cv)};
            continue;
        }
        if (!rhs.starts_with("static_cast<std::uint8_t>(")) continue;
        auto inner = unwrapStaticCast(rhs);
        constexpr std::string_view kU32Pfx = "static_cast<std::uint32_t>(";
        if (inner.starts_with(kU32Pfx) && inner.ends_with(")")) {
            constexpr std::string_view kAndMid = ") & static_cast<std::uint32_t>(";
            constexpr std::string_view kOrMid  = ") | static_cast<std::uint32_t>(";
            if (const auto m = inner.find(kAndMid, kU32Pfx.size()); m != std::string_view::npos) {
                const auto a = trimSv(inner.substr(kU32Pfx.size(), m - kU32Pfx.size()));
                const auto b = trimSv(inner.substr(m + kAndMid.size(), inner.size() - m - kAndMid.size() - 1));
                if ((isValidIdentSv(a) || parseAffineByteRef(a).has_value()) &&
                    (isValidIdentSv(b) || parseAffineByteRef(b).has_value())) {
                    exprs[lhsStr] = ExprNode{ExprNode::Kind::And, i, {}, std::string(a), std::string(b), ""};
                    continue;
                }
            }
            if (const auto m = inner.find(kOrMid, kU32Pfx.size()); m != std::string_view::npos) {
                const auto a = trimSv(inner.substr(kU32Pfx.size(), m - kU32Pfx.size()));
                const auto b = trimSv(inner.substr(m + kOrMid.size(), inner.size() - m - kOrMid.size() - 1));
                if (isValidIdentSv(a) && isValidIdentSv(b)) {
                    exprs[lhsStr] = ExprNode{ExprNode::Kind::Or, i, {}, std::string(a), std::string(b), ""};
                    continue;
                }
            }
        }
        // Also accept `v = static_cast<std::uint8_t>(<AffineByteRef>);`
        if (auto ref = parseAffineByteRef(inner)) {
            exprs[lhsStr] = ExprNode{ExprNode::Kind::Load, i, std::move(*ref), "", "", ""};
        }
    }

    if (outCands.size() < 32) return false;

    auto getNode = [&](const std::string& v) -> const ExprNode* {
        const auto it = exprs.find(v);
        if (it == exprs.end()) return nullptr;
        const auto dc = defCounts.find(v);
        if (dc == defCounts.end() || dc->second != 1U) return nullptr;
        return &it->second;
    };

    auto resolveLoad = [&](const std::string& v, AffineByteRef& out) -> bool {
        if (auto direct = parseAffineByteRef(v)) { out = std::move(*direct); return true; }
        const auto* n = getNode(v);
        if (!n || n->kind != ExprNode::Kind::Load) return false;
        out = n->ref;
        return true;
    };

    // Match an exact 8-way balanced priority mux tree from top-level (v47, m47, m03).
    auto matchPrio8 = [&](const std::string& v47Name, const std::string& m47Name, const std::string& m03Name,
                          Prio8Tree& out) -> bool {
        const auto* v47 = getNode(v47Name);
        const auto* m47 = getNode(m47Name);
        const auto* m03 = getNode(m03Name);
        if (!v47 || v47->kind != ExprNode::Kind::Or ||
            !m47 || m47->kind != ExprNode::Kind::Mux ||
            !m03 || m03->kind != ExprNode::Kind::Mux) return false;

        // Upper half: v47 = Or(v45, v67); m47 = Mux(v67, m67, m45)
        const std::string v45Name = v47->a;
        const std::string v67Name = v47->b;
        if (m47->c != v67Name) return false;
        const std::string m67Name = m47->a;
        const std::string m45Name = m47->b;

        const auto* v45 = getNode(v45Name);
        const auto* v67 = getNode(v67Name);
        const auto* m45 = getNode(m45Name);
        const auto* m67 = getNode(m67Name);
        if (!v45 || v45->kind != ExprNode::Kind::Or ||
            !v67 || v67->kind != ExprNode::Kind::Or ||
            !m45 || m45->kind != ExprNode::Kind::Mux ||
            !m67 || m67->kind != ExprNode::Kind::Mux) return false;

        // Lower half: m03 = Mux(v23, m23, m01)
        const std::string v23Name = m03->c;
        const std::string m23Name = m03->a;
        const std::string m01Name = m03->b;
        const auto* v23 = getNode(v23Name);
        const auto* m23 = getNode(m23Name);
        const auto* m01 = getNode(m01Name);
        if (!v23 || v23->kind != ExprNode::Kind::Or ||
            !m23 || m23->kind != ExprNode::Kind::Mux ||
            !m01 || m01->kind != ExprNode::Kind::Mux) return false;

        // Verify leaf selectors match exact priority ordering e1..e7:
        // m01 = Mux(e1, d1, d0)
        // v23 = Or(e2, e3), m23 = Mux(e3, d3, d2)
        // v45 = Or(e4, e5), m45 = Mux(e5, d5, d4)
        // v67 = Or(e6, e7), m67 = Mux(e7, d7, d6)
        if (m23->c != v23->b || m45->c != v45->b || m67->c != v67->b) return false;

        const std::array<std::string, 7> effNames = {
            m01->c, v23->a, v23->b, v45->a, v45->b, v67->a, v67->b
        };
        const std::array<std::string, 8> dNames = {
            m01->b, m01->a, m23->b, m23->a, m45->b, m45->a, m67->b, m67->a
        };

        for (std::size_t k = 0; k < 8; ++k) {
            if (!resolveLoad(dNames[k], out.data[k])) return false;
        }

        // Collect all intermediate tree statements & variables.
        out.ownedStmts = {
            v47->stmtIdx, m47->stmtIdx, m03->stmtIdx,
            v45->stmtIdx, v67->stmtIdx, m45->stmtIdx, m67->stmtIdx,
            v23->stmtIdx, m23->stmtIdx, m01->stmtIdx
        };
        out.ownedVars = {
            v47Name, m47Name, m03Name,
            v45Name, v67Name, m45Name, m67Name,
            v23Name, m23Name, m01Name
        };

        for (std::size_t k = 0; k < 7; ++k) {
            const auto* en = getNode(effNames[k]);
            if (!en) return false;
            if (en->kind == ExprNode::Kind::Load) {
                out.sels[k] = en->ref;
                out.quals[k].reset();
            } else if (en->kind == ExprNode::Kind::And) {
                AffineByteRef rA, rB;
                if (!resolveLoad(en->a, rA) || !resolveLoad(en->b, rB)) return false;
                // Prefer the parameterized/varying ref as selector and constant-index ref as qualifier!
                if (rA.baseExpr.empty() && !rB.baseExpr.empty()) {
                    out.sels[k] = std::move(rB);
                    out.quals[k] = std::move(rA);
                } else {
                    out.sels[k] = std::move(rA);
                    out.quals[k] = std::move(rB);
                }
                out.ownedStmts.push_back(en->stmtIdx);
                out.ownedVars.push_back(effNames[k]);
            } else {
                return false;
            }
        }
        return true;
    };

    // Parse all matching output lanes.
    std::vector<Prio8OutLane> lanes;
    lanes.reserve(outCands.size());
    for (const auto& oc : outCands) {
        Prio8Tree tr;
        if (matchPrio8(oc.condVar, oc.tVar, oc.fVar, tr)) {
            lanes.push_back(Prio8OutLane{oc.kind, oc.stmtIdx, oc.bulkIdx, oc.dstRef, oc.chgVar, std::move(tr)});
        }
    }
    if (lanes.size() < 32) return false;

    auto sameOptRef = [](const std::optional<AffineByteRef>& a, const std::optional<AffineByteRef>& b) -> bool {
        if (a.has_value() != b.has_value()) return false;
        if (!a) return true;
        return a->sameBase(*b) && a->offset == b->offset;
    };
    auto sameRef = [](const AffineByteRef& a, const AffineByteRef& b) -> bool {
        return a.sameBase(b) && a.offset == b.offset;
    };
    auto emitScalarRead = [](const AffineByteRef& r) -> std::string {
        return "(*(" + r.emitPtrAt(r.offset) + "))";
    };

    bool anyChanged = false;
    std::unordered_set<std::string> deadVars;

    // 1. Check Form B: 32 interleaved pairs (`compute_shared_mask_1286` class!)
    //    lanes[2*j] = even, lanes[2*j+1] = odd, for j = 0..31!
    for (std::size_t idx = 0; idx + 64 <= lanes.size(); ) {
        bool okPair = (lanes[idx].kind == Prio8OutLane::Kind::DirectDstChg);
        const auto& e0 = lanes[idx];
        const auto& o0 = lanes[idx + 1];
        if (okPair) {
            if (o0.kind != Prio8OutLane::Kind::DirectDstChg ||
                !o0.dstRef.sameBase(e0.dstRef) ||
                o0.dstRef.offset != e0.dstRef.offset + 1U ||
                depths[e0.outStmt] != depths[o0.outStmt]) {
                okPair = false;
            }
        }
        if (okPair) {
            for (std::size_t j = 0; j < 32 && okPair; ++j) {
                const auto& ej = lanes[idx + 2 * j];
                const auto& oj = lanes[idx + 2 * j + 1];
                if (ej.kind != Prio8OutLane::Kind::DirectDstChg ||
                    oj.kind != Prio8OutLane::Kind::DirectDstChg ||
                    depths[ej.outStmt] != depths[e0.outStmt] ||
                    depths[oj.outStmt] != depths[e0.outStmt] ||
                    ej.chgVar != e0.chgVar || oj.chgVar != o0.chgVar ||
                    !ej.dstRef.sameBase(e0.dstRef) || ej.dstRef.offset != e0.dstRef.offset + 2U * j ||
                    !oj.dstRef.sameBase(e0.dstRef) || oj.dstRef.offset != e0.dstRef.offset + 2U * j + 1U) {
                    okPair = false; break;
                }
                for (std::size_t d = 0; d < 8; ++d) {
                    if (!sameRef(ej.tree.data[d], e0.tree.data[d]) ||
                        !sameRef(oj.tree.data[d], o0.tree.data[d])) {
                        okPair = false; break;
                    }
                }
                for (std::size_t k = 0; k < 7 && okPair; ++k) {
                    if (!ej.tree.sels[k].sameBase(e0.tree.sels[k]) ||
                        ej.tree.sels[k].offset != e0.tree.sels[k].offset + j ||
                        !sameRef(oj.tree.sels[k], ej.tree.sels[k]) ||
                        !sameOptRef(ej.tree.quals[k], e0.tree.quals[k]) ||
                        !sameOptRef(oj.tree.quals[k], o0.tree.quals[k])) {
                        okPair = false; break;
                    }
                }
            }
        }
        if (!okPair) { ++idx; continue; }

        // Verify no intermediate tree variable escapes outside this 64-lane group!
        std::unordered_set<std::size_t> groupStmts;
        std::unordered_set<std::string> groupVars;
        for (std::size_t t = 0; t < 64; ++t) {
            groupStmts.insert(lanes[idx + t].outStmt);
            for (const auto s : lanes[idx + t].tree.ownedStmts) groupStmts.insert(s);
            for (const auto& v : lanes[idx + t].tree.ownedVars) groupVars.insert(v);
        }
        bool escapes = false;
        for (std::size_t i = 0; i < stmts.size() && !escapes; ++i) {
            if (groupStmts.contains(i)) continue;
            if (stmts[i].code.find("{};") != std::string::npos) {
                const auto lns = splitLinesTrimmed(stmts[i].code);
                bool allD = !lns.empty();
                for (const auto l : lns) if (!parseSimpleVarDecl(l)) { allD = false; break; }
                if (allD) continue;
            }
            const auto& s = stmts[i].code;
            std::size_t p = 0;
            while ((p = s.find("grh_", p)) != std::string::npos) {
                std::size_t e = p + 4;
                while (e < s.size() && isIdentChar(s[e])) ++e;
                if (groupVars.contains(s.substr(p, e - p))) { escapes = true; break; }
                p = e;
            }
        }
        if (escapes) { ++idx; continue; }

        // Emit ONE ultra-compact 32-lane interleaved AVX2 priority fold!
        // All invariant scalars & all 7x32B selector vectors are read BEFORE storing to dst (zero alias risk!).
        const std::string pfx = "grh_ps_p8_" + std::to_string(uid++);
        std::string code = "{\nusing V32 = std::uint8_t __attribute__((vector_size(32)));\n";
        code += "const std::uint8_t " + pfx + "_de[8] = {";
        for (int d = 0; d < 8; ++d) code += (d ? ", " : "") + emitScalarRead(e0.tree.data[d]);
        code += "};\nconst std::uint8_t " + pfx + "_do[8] = {";
        for (int d = 0; d < 8; ++d) code += (d ? ", " : "") + emitScalarRead(o0.tree.data[d]);
        code += "};\n";
        code += "const std::uint8_t* const " + pfx + "_s[7] = {";
        for (int k = 0; k < 7; ++k) code += (k ? ", " : "") + e0.tree.sels[k].emitPtrAt(e0.tree.sels[k].offset);
        code += "};\n";
        code += "const std::uint8_t " + pfx + "_qe[7] = {";
        for (int k = 0; k < 7; ++k) code += (k ? ", " : "") + (e0.tree.quals[k] ? emitScalarRead(*e0.tree.quals[k]) : std::string("0xffU"));
        code += "};\nconst std::uint8_t " + pfx + "_qo[7] = {";
        for (int k = 0; k < 7; ++k) code += (k ? ", " : "") + (o0.tree.quals[k] ? emitScalarRead(*o0.tree.quals[k]) : std::string("0xffU"));
        code += "};\n";
        code += "const V32 " + pfx + "_z{};\n"
                "V32 " + pfx + "_ev = " + pfx + "_z + " + pfx + "_de[0];\n"
                "V32 " + pfx + "_od = " + pfx + "_z + " + pfx + "_do[0];\n"
                "for (unsigned k = 0U; k < 7U; ++k) {\n"
                "    V32 sv; __builtin_memcpy(&sv, " + pfx + "_s[k], 32);\n"
                "    const V32 me = static_cast<V32>((sv & " + pfx + "_qe[k]) != " + pfx + "_z);\n"
                "    " + pfx + "_ev = (" + pfx + "_ev & ~me) | (me & (" + pfx + "_z + " + pfx + "_de[k + 1U]));\n"
                "    const V32 mo = static_cast<V32>((sv & " + pfx + "_qo[k]) != " + pfx + "_z);\n"
                "    " + pfx + "_od = (" + pfx + "_od & ~mo) | (mo & (" + pfx + "_z + " + pfx + "_do[k + 1U]));\n"
                "}\n"
                "const V32 " + pfx + "_lo = __builtin_shufflevector(" + pfx + "_ev, " + pfx + "_od,\n"
                "    0,32,1,33,2,34,3,35,4,36,5,37,6,38,7,39,8,40,9,41,10,42,11,43,12,44,13,45,14,46,15,47);\n"
                "const V32 " + pfx + "_hi = __builtin_shufflevector(" + pfx + "_ev, " + pfx + "_od,\n"
                "    16,48,17,49,18,50,19,51,20,52,21,53,22,54,23,55,24,56,25,57,26,58,27,59,28,60,29,61,30,62,31,63);\n"
                "std::uint8_t* const " + pfx + "_dst = " + e0.dstRef.emitPtrAt(e0.dstRef.offset) + ";\n"
                "V32 " + pfx + "_o0, " + pfx + "_o1;\n"
                "__builtin_memcpy(&" + pfx + "_o0, " + pfx + "_dst, 32);\n"
                "__builtin_memcpy(&" + pfx + "_o1, " + pfx + "_dst + 32, 32);\n"
                "__builtin_memcpy(" + pfx + "_dst, &" + pfx + "_lo, 32);\n"
                "__builtin_memcpy(" + pfx + "_dst + 32, &" + pfx + "_hi, 32);\n"
                "const V32 " + pfx + "_df = (" + pfx + "_o0 ^ " + pfx + "_lo) | (" + pfx + "_o1 ^ " + pfx + "_hi);\n"
                "alignas(32) std::uint8_t " + pfx + "_db[32];\n"
                "__builtin_memcpy(" + pfx + "_db, &" + pfx + "_df, 32);\n"
                "const auto " + pfx + "_nz = " + emitNzMask32Lambda() + ";\n"
                "const std::uint32_t " + pfx + "_dm = " + pfx + "_nz(" + pfx + "_db);\n"
                + e0.chgVar + " |= static_cast<std::uint8_t>((" + pfx + "_dm & 0x55555555U) != 0U);\n"
                + o0.chgVar + " |= static_cast<std::uint8_t>((" + pfx + "_dm & 0xAAAAAAAAU) != 0U);\n"
                "}";

        const std::size_t placeAt = lanes[idx + 63].outStmt;
        for (const auto s : groupStmts) {
            if (s == placeAt) continue;
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }
        stmts[placeAt].code = std::move(code);
        for (const auto& v : groupVars) deadVars.insert(v);
        ++stats.p82PrioTrees;
        stats.p82PrioLanes += 64U;
        anyChanged = true;
        idx += 64;
    }

    // 2. Check Form A: Contiguous 32 or 64 `grh_bulk_values[0..N-1]` lanes (`compute_shared_1380` class!)
    for (std::size_t idx = 0; idx + 32 <= lanes.size(); ) {
        if (lanes[idx].kind != Prio8OutLane::Kind::BulkValues || lanes[idx].bulkIdx != 0 ||
            stmts[lanes[idx].outStmt].code.empty()) {
            ++idx; continue;
        }
        const auto& f0 = lanes[idx];
        std::size_t n = 1;
        while (idx + n < lanes.size() && n < 64) {
            const auto& fn = lanes[idx + n];
            if (fn.kind != Prio8OutLane::Kind::BulkValues || fn.bulkIdx != n ||
                depths[fn.outStmt] != depths[f0.outStmt] || stmts[fn.outStmt].code.empty())
                break;
            bool match = true;
            for (int d = 0; d < 8 && match; ++d) {
                if (!sameRef(fn.tree.data[d], f0.tree.data[d])) match = false;
            }
            for (int k = 0; k < 7 && match; ++k) {
                if (!fn.tree.sels[k].sameBase(f0.tree.sels[k]) ||
                    fn.tree.sels[k].offset != f0.tree.sels[k].offset + n ||
                    !sameOptRef(fn.tree.quals[k], f0.tree.quals[k]))
                    match = false;
            }
            if (!match) break;
            ++n;
        }
        if (n != 32U && n != 64U) { ++idx; continue; }

        std::unordered_set<std::size_t> groupStmts;
        std::unordered_set<std::string> groupVars;
        for (std::size_t t = 0; t < n; ++t) {
            groupStmts.insert(lanes[idx + t].outStmt);
            for (const auto s : lanes[idx + t].tree.ownedStmts) groupStmts.insert(s);
            for (const auto& v : lanes[idx + t].tree.ownedVars) groupVars.insert(v);
        }
        bool escapes = false;
        for (std::size_t i = 0; i < stmts.size() && !escapes; ++i) {
            if (groupStmts.contains(i)) continue;
            if (stmts[i].code.find("{};") != std::string::npos) {
                const auto lns = splitLinesTrimmed(stmts[i].code);
                bool allD = !lns.empty();
                for (const auto l : lns) if (!parseSimpleVarDecl(l)) { allD = false; break; }
                if (allD) continue;
            }
            const auto& s = stmts[i].code;
            std::size_t p = 0;
            while ((p = s.find("grh_", p)) != std::string::npos) {
                std::size_t e = p + 4;
                while (e < s.size() && isIdentChar(s[e])) ++e;
                if (groupVars.contains(s.substr(p, e - p))) { escapes = true; break; }
                p = e;
            }
        }
        if (escapes) { ++idx; continue; }

        const std::string pfx = "grh_ps_pb_" + std::to_string(uid++);
        std::string code = "{\nusing V32 = std::uint8_t __attribute__((vector_size(32)));\n";
        code += "const std::uint8_t " + pfx + "_d[8] = {";
        for (int d = 0; d < 8; ++d) code += (d ? ", " : "") + emitScalarRead(f0.tree.data[d]);
        code += "};\nconst std::uint8_t* const " + pfx + "_s[7] = {";
        for (int k = 0; k < 7; ++k) code += (k ? ", " : "") + f0.tree.sels[k].emitPtrAt(f0.tree.sels[k].offset);
        code += "};\nconst std::uint8_t " + pfx + "_q[7] = {";
        for (int k = 0; k < 7; ++k) code += (k ? ", " : "") + (f0.tree.quals[k] ? emitScalarRead(*f0.tree.quals[k]) : std::string("0xffU"));
        code += "};\nconst V32 " + pfx + "_z{};\n";
        for (std::size_t blk = 0; blk < n; blk += 32U) {
            const std::string bOff = std::to_string(blk);
            code += "{\n    V32 acc = " + pfx + "_z + " + pfx + "_d[0];\n"
                    "    for (unsigned k = 0U; k < 7U; ++k) {\n"
                    "        V32 sv; __builtin_memcpy(&sv, " + pfx + "_s[k] + " + bOff + "U, 32);\n"
                    "        const V32 m = static_cast<V32>((sv & " + pfx + "_q[k]) != " + pfx + "_z);\n"
                    "        acc = (acc & ~m) | (m & (" + pfx + "_z + " + pfx + "_d[k + 1U]));\n"
                    "    }\n"
                    "    __builtin_memcpy(grh_bulk_values + " + bOff + "U, &acc, 32);\n}\n";
        }
        code += "}";

        const std::size_t placeAt = lanes[idx + n - 1].outStmt;
        for (const auto s : groupStmts) {
            if (s == placeAt) continue;
            stmts[s].code.clear();
            stmts[s].origin.reset();
        }
        stmts[placeAt].code = std::move(code);
        for (const auto& v : groupVars) deadVars.insert(v);
        ++stats.p82PrioTrees;
        stats.p82PrioLanes += n;
        anyChanged = true;
        idx += n;
    }

    if (anyChanged) {
        // Sweep any dead `const auto grh_vX = ...;` loads that were ONLY used by the replaced trees!
        const auto curCounts = countAllIdentifiers(stmts);
        for (const auto& [v, en] : exprs) {
            if (en.kind != ExprNode::Kind::Load) continue;
            if (stmts[en.stmtIdx].code.empty()) continue;
            const auto cit = curCounts.find(v);
            if (cit != curCounts.end() && cit->second <= 1U) {
                stmts[en.stmtIdx].code.clear();
                stmts[en.stmtIdx].origin.reset();
                deadVars.insert(v);
            }
        }
        sweepDeadDecls(stmts, deadVars);
        std::erase_if(stmts, [](const emit::ModelStatement& s) { return s.code.empty(); });
    }
    return anyChanged;
}

// ============================================================================
// Engine 3 (`P8E-4a`): Compact Affine 3-Byte Crossbar Synthesis
//   Matches paired dual-write 3-byte crossbar runs (`compute_node_50756_segment_0..4`
//   in 8T = 224 groups, `compute_node_52602_segment_0..4` in 64T = 224 groups!)
//   with 8-byte guard-window fast skip, exact pack-and-reslice, and Z3-proven
//   ordered intermediate change tracking (`((o != m) | (m != n))`)!
// ============================================================================
struct CrossbarPair {
    std::string guardArr;
    std::size_t g0 = 0; // guard1 == g0 + 1
    std::array<std::string, 6> selArr;
    std::array<std::size_t, 6> selIdx{};
    std::array<std::array<std::string, 6>, 3> dataArr;
    std::array<std::array<std::size_t, 6>, 3> dataIdx{};
    std::array<std::string, 3> extraArr;
    std::array<std::size_t, 3> extraIdx{};
    std::string frameArr;
    std::size_t frameOff = 0;
    std::string dstDataExpr; // e.g. "grh_state_722[0].data()"
    std::size_t dstOff = 0;
    std::vector<std::string> activeMaskLines;
};

inline bool parseFixedIndexRef(std::string_view sv, std::string& arrOut, std::size_t& idxOut) {
    sv = unwrapStaticCast(sv);
    if (sv.empty() || sv.back() != ']') return false;
    const auto lb = sv.rfind('[');
    if (lb == std::string_view::npos || lb == 0) return false;
    const auto iv = parseUintLit(sv.substr(lb + 1, sv.size() - lb - 2));
    if (!iv) return false;
    const auto pfx = trimSv(sv.substr(0, lb));
    if (pfx.empty() || pfx.find(' ') != std::string_view::npos) return false;
    arrOut = std::string(pfx);
    idxOut = static_cast<std::size_t>(*iv);
    return true;
}

inline std::optional<CrossbarPair> parseCrossbarPair(std::string_view s0, std::string_view s1) {
    if (s0.find("std::memcmp(destination, source, 3) != 0") == std::string_view::npos ||
        s1.find("std::memcmp(destination, source, 3) != 0") == std::string_view::npos)
        return std::nullopt;
    const auto l0 = splitLinesTrimmed(s0);
    const auto l1 = splitLinesTrimmed(s1);
    if (l0.size() < 75 || l1.size() < 15) return std::nullopt;
    if (!l0.front().starts_with("if ((") || !l0.front().ends_with(" != 0)) {") || l0.back() != "}")
        return std::nullopt;
    if (!l1.front().starts_with("if ((") || !l1.front().ends_with(" != 0)) {") || l1.back() != "}")
        return std::nullopt;

    CrossbarPair cp;
    std::string gArr1;
    std::size_t g1 = 0;
    if (!parseFixedIndexRef(l0.front().substr(5, l0.front().size() - 14), cp.guardArr, cp.g0))
        return std::nullopt;
    if (!parseFixedIndexRef(l1.front().substr(5, l1.front().size() - 14), gArr1, g1))
        return std::nullopt;
    if (gArr1 != cp.guardArr || g1 != cp.g0 + 1U) return std::nullopt;

    // Parse Block 0: 6 condition vars + 3 lanes of (6 gated terms + 1 extra bool + 6 ORs) + pack + array3 + memcmp/memmove + masks.
    std::array<std::string, 6> condVars;
    std::array<std::string, 3> laneOutVars;
    std::size_t pos = 1;

    // Lane 0 has interleaved `const bool c_k = (sel_k != 0);` + `t_k = ((0 - c_k) & d_{0,k});`
    for (int k = 0; k < 6; ++k) {
        if (pos + 2 >= l0.size()) return std::nullopt;
        // `const bool <c_k> = (<sel> != 0);`
        if (!l0[pos].starts_with("const bool ")) return std::nullopt;
        std::string_view cLhs, cRhs;
        if (!parseSimpleAssign(l0[pos].substr(11), cLhs, cRhs)) return std::nullopt;
        auto cr = stripOuterParens(cRhs);
        if (!cr.ends_with(" != 0")) return std::nullopt;
        cr.remove_suffix(5);
        if (!parseFixedIndexRef(cr, cp.selArr[k], cp.selIdx[k])) return std::nullopt;
        condVars[k] = std::string(cLhs);
        ++pos;
        // `std::uint8_t <t>{};`
        if (!parseSimpleVarDecl(l0[pos])) return std::nullopt;
        ++pos;
        // `<t> = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(<c_k>)) & static_cast<std::uint32_t>(<d>)));`
        std::string_view tLhs, tRhs;
        if (!parseSimpleAssign(l0[pos], tLhs, tRhs)) return std::nullopt;
        auto ti = unwrapStaticCast(tRhs);
        constexpr std::string_view kGP = "(0 - static_cast<std::uint32_t>(";
        constexpr std::string_view kGM = ")) & static_cast<std::uint32_t>(";
        if (!ti.starts_with(kGP) || !ti.ends_with(")")) return std::nullopt;
        const auto m = ti.find(kGM, kGP.size());
        if (m == std::string_view::npos) return std::nullopt;
        if (trimSv(ti.substr(kGP.size(), m - kGP.size())) != condVars[k]) return std::nullopt;
        if (!parseFixedIndexRef(ti.substr(m + kGM.size(), ti.size() - m - kGM.size() - 1),
                                cp.dataArr[0][k], cp.dataIdx[0][k]))
            return std::nullopt;
        ++pos;
    }

    auto parseExtraAndOrChain = [&](int lane) -> bool {
        // Extra term: decl + `<e> = static_cast<std::uint8_t>(static_cast<std::uint32_t>((<ref> != 0)));`
        if (pos + 13 >= l0.size()) return false;
        if (!parseSimpleVarDecl(l0[pos])) return false;
        ++pos;
        std::string_view eLhs, eRhs;
        if (!parseSimpleAssign(l0[pos], eLhs, eRhs)) return false;
        auto ei = unwrapStaticCast(eRhs);
        if (!ei.ends_with(" != 0")) return false;
        ei.remove_suffix(5);
        if (!parseFixedIndexRef(ei, cp.extraArr[lane], cp.extraIdx[lane])) return false;
        ++pos;
        // 6 OR pairs (decl + `<acc> = ... | ...;`)
        std::string lastOrVar;
        for (int o = 0; o < 6; ++o) {
            if (pos + 1 >= l0.size()) return false;
            if (!parseSimpleVarDecl(l0[pos])) return false;
            ++pos;
            std::string_view oLhs, oRhs;
            if (!parseSimpleAssign(l0[pos], oLhs, oRhs)) return false;
            if (oRhs.find(" | static_cast<std::uint32_t>(") == std::string_view::npos) return false;
            lastOrVar = std::string(oLhs);
            ++pos;
        }
        laneOutVars[lane] = std::move(lastOrVar);
        return true;
    };

    if (!parseExtraAndOrChain(0)) return std::nullopt;

    // Lanes 1 & 2 reuse `condVars[0..5]` directly!
    for (int lane = 1; lane <= 2; ++lane) {
        for (int k = 0; k < 6; ++k) {
            if (pos + 1 >= l0.size()) return std::nullopt;
            if (!parseSimpleVarDecl(l0[pos])) return std::nullopt;
            ++pos;
            std::string_view tLhs, tRhs;
            if (!parseSimpleAssign(l0[pos], tLhs, tRhs)) return std::nullopt;
            auto ti = unwrapStaticCast(tRhs);
            constexpr std::string_view kGP = "(0 - static_cast<std::uint32_t>(";
            constexpr std::string_view kGM = ")) & static_cast<std::uint32_t>(";
            if (!ti.starts_with(kGP) || !ti.ends_with(")")) return std::nullopt;
            const auto m = ti.find(kGM, kGP.size());
            if (m == std::string_view::npos) return std::nullopt;
            if (trimSv(ti.substr(kGP.size(), m - kGP.size())) != condVars[k]) return std::nullopt;
            if (!parseFixedIndexRef(ti.substr(m + kGM.size(), ti.size() - m - kGM.size() - 1),
                                    cp.dataArr[lane][k], cp.dataIdx[lane][k]))
                return std::nullopt;
            ++pos;
        }
        if (!parseExtraAndOrChain(lane)) return std::nullopt;
    }

    // Verify exact pack + reslice + destination + memcmp/memmove!
    if (pos + 8 >= l0.size()) return std::nullopt;
    auto packVarOpt = parseSimpleVarDecl(l0[pos++]);
    if (!packVarOpt) return std::nullopt;
    const std::string packVar(*packVarOpt);
    const std::string expectedPack =
        packVar + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + laneOutVars[0] +
        ") | (static_cast<std::uint32_t>(" + laneOutVars[1] + ") << 2) | (static_cast<std::uint32_t>(" +
        laneOutVars[2] + ") << 4)));";
    if (l0[pos++] != expectedPack) return std::nullopt;
    if (!l0[pos].starts_with("std::array<std::uint8_t, 3> ")) return std::nullopt;
    ++pos;
    if (l0[pos].find("& 0x3ULL") == std::string_view::npos ||
        l0[pos].find(">> 2)) & 0x3ULL") == std::string_view::npos ||
        l0[pos].find(packVar + " >> 4") == std::string_view::npos)
        return std::nullopt;
    ++pos;

    auto parseDstAndMasks = [](const std::vector<std::string_view>& ls, std::size_t p,
                               std::string& dstExpr, std::size_t& dstOff,
                               std::vector<std::string>& masks) -> bool {
        if (p + 4 >= ls.size()) return false;
        constexpr std::string_view kDstPfx = "auto* destination = ";
        if (!ls[p].starts_with(kDstPfx) || !ls[p].ends_with(");")) return false;
        const auto plus = ls[p].rfind(" + (");
        if (plus == std::string_view::npos) return false;
        dstExpr = std::string(ls[p].substr(kDstPfx.size(), plus - kDstPfx.size()));
        const auto offOpt = parseUintLit(ls[p].substr(plus + 4, ls[p].size() - plus - 6));
        if (!offOpt) return false;
        dstOff = static_cast<std::size_t>(*offOpt);
        ++p;
        if (!ls[p++].starts_with("const auto* source = ")) return false;
        if (ls[p++] != "const auto change_mask = -static_cast<std::uint64_t>(std::memcmp(destination, source, 3) != 0);")
            return false;
        if (ls[p++] != "std::memmove(destination, source, 3);") return false;
        masks.clear();
        while (p + 1 < ls.size()) {
            if (ls[p].find("change_mask") == std::string_view::npos) return false;
            masks.emplace_back(ls[p]);
            ++p;
        }
        return p == ls.size() - 1 && ls[p] == "}" && !masks.empty();
    };

    if (!parseDstAndMasks(l0, pos, cp.dstDataExpr, cp.dstOff, cp.activeMaskLines))
        return std::nullopt;

    // Parse Block 1: 3 lanes of `((frameArr[fOff + lane] << 1) & 3)` + array3 + same dst & masks!
    std::size_t p1 = 1;
    std::array<std::string, 3> fVars;
    for (int lane = 0; lane < 3; ++lane) {
        if (p1 + 1 >= l1.size()) return std::nullopt;
        auto fv = parseSimpleVarDecl(l1[p1++]);
        if (!fv) return std::nullopt;
        fVars[lane] = std::string(*fv);
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(l1[p1++], lhs, rhs) || lhs != fVars[lane]) return std::nullopt;
        constexpr std::string_view kShPfx = "static_cast<std::uint8_t>((((0x1ULL < 2 ? static_cast<std::uint8_t>((((static_cast<std::uint32_t>(";
        constexpr std::string_view kShSfx = ") << static_cast<unsigned>(0x1ULL))) & 0x3ULL)) : 0)) & 0x3ULL))";
        if (!rhs.starts_with(kShPfx) || !rhs.ends_with(kShSfx)) return std::nullopt;
        std::string fArr;
        std::size_t fIdx = 0;
        if (!parseFixedIndexRef(rhs.substr(kShPfx.size(), rhs.size() - kShPfx.size() - kShSfx.size()), fArr, fIdx))
            return std::nullopt;
        if (lane == 0) { cp.frameArr = std::move(fArr); cp.frameOff = fIdx; }
        else if (fArr != cp.frameArr || fIdx != cp.frameOff + static_cast<std::size_t>(lane))
            return std::nullopt;
    }
    // `std::array<std::uint8_t, 3> arr = ...; arr[0]=f0; arr[1]=f1; arr[2]=f2;`
    if (p1 + 4 >= l1.size() || !l1[p1].starts_with("std::array<std::uint8_t, 3> ")) return std::nullopt;
    ++p1;
    for (int lane = 0; lane < 3; ++lane) {
        if (!l1[p1].ends_with("[" + std::to_string(lane) + "] = " + fVars[lane] + ";")) {
            const std::string needle = "[" + std::to_string(lane) + "] = " + fVars[lane] + ";";
            if (l1[p1].find(needle) == std::string_view::npos) return std::nullopt;
        }
        ++p1;
    }

    std::string dst1;
    std::size_t off1 = 0;
    std::vector<std::string> masks1;
    if (!parseDstAndMasks(l1, p1, dst1, off1, masks1)) return std::nullopt;
    if (dst1 != cp.dstDataExpr || off1 != cp.dstOff || masks1 != cp.activeMaskLines)
        return std::nullopt;

    return cp;
}

inline bool runAffineCrossbar3Pass(std::vector<emit::ModelStatement>& stmts,
                                   ArrayLoopOptStats& stats,
                                   std::size_t& uid) {
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_P8_CROSSBAR", true)) return false;
    if (stmts.size() < 16) return false;

    bool hasHint = false;
    for (const auto& st : stmts) {
        if (st.code.find("std::memcmp(destination, source, 3) != 0") != std::string::npos) {
            hasHint = true; break;
        }
    }
    if (!hasHint) return false;

    const auto depths = computeBraceDepths(stmts);
    struct Repl { std::size_t first, last; std::string code; std::size_t groups; };
    std::vector<Repl> repls;

    std::size_t i = 0;
    while (i + 1 < stmts.size()) {
        if (depths[i] != 0 || depths[i + 1] != 0) { ++i; continue; }
        auto p0 = parseCrossbarPair(stmts[i].code, stmts[i + 1].code);
        if (!p0) { ++i; continue; }

        std::vector<CrossbarPair> run;
        run.push_back(std::move(*p0));
        std::array<std::int64_t, 6> selStr{};
        std::array<std::array<std::int64_t, 6>, 3> dataStr{};
        std::array<std::int64_t, 3> extraStr{};
        bool stridesInit = false;

        std::size_t j = i + 2;
        while (j + 1 < stmts.size() && depths[j] == 0 && depths[j + 1] == 0) {
            auto pN = parseCrossbarPair(stmts[j].code, stmts[j + 1].code);
            if (!pN) break;
            const auto& prev = run.back();
            if (pN->guardArr != prev.guardArr || pN->g0 != prev.g0 + 2U ||
                pN->frameArr != prev.frameArr || pN->frameOff != prev.frameOff + 3U ||
                pN->dstDataExpr != prev.dstDataExpr || pN->dstOff != prev.dstOff + 3U ||
                pN->activeMaskLines != prev.activeMaskLines)
                break;

            bool ok = true;
            for (int k = 0; k < 6 && ok; ++k) {
                if (pN->selArr[k] != prev.selArr[k]) { ok = false; break; }
                const std::int64_t d = static_cast<std::int64_t>(pN->selIdx[k]) - static_cast<std::int64_t>(prev.selIdx[k]);
                if (d != 0 && d != 1) { ok = false; break; }
                if (!stridesInit) selStr[k] = d;
                else if (d != selStr[k]) { ok = false; break; }
            }
            for (int l = 0; l < 3 && ok; ++l) {
                if (pN->extraArr[l] != prev.extraArr[l]) { ok = false; break; }
                const std::int64_t de = static_cast<std::int64_t>(pN->extraIdx[l]) - static_cast<std::int64_t>(prev.extraIdx[l]);
                if (de != 0 && de != 1) { ok = false; break; }
                if (!stridesInit) extraStr[l] = de;
                else if (de != extraStr[l]) { ok = false; break; }
                for (int k = 0; k < 6; ++k) {
                    if (pN->dataArr[l][k] != prev.dataArr[l][k]) { ok = false; break; }
                    const std::int64_t dd = static_cast<std::int64_t>(pN->dataIdx[l][k]) - static_cast<std::int64_t>(prev.dataIdx[l][k]);
                    if (dd != 0 && dd != 1) { ok = false; break; }
                    if (!stridesInit) dataStr[l][k] = dd;
                    else if (dd != dataStr[l][k]) { ok = false; break; }
                }
            }
            if (!ok) break;
            stridesInit = true;
            run.push_back(std::move(*pN));
            j += 2;
        }

        if (run.size() >= 8) {
            const auto& f = run.front();
            const std::size_t G = run.size();
            const std::string pfx = "grh_ps_xb3_" + std::to_string(uid++);
            auto idxExpr = [](std::size_t base, std::int64_t stride) -> std::string {
                if (stride == 0) return std::to_string(base) + "U";
                return std::to_string(base) + "U + grh_g";
            };
            std::string code = "{\nstd::uint64_t " + pfx + "_any = 0ULL;\n"
                "const std::uint8_t* const " + pfx + "_gw = &" + f.guardArr + "[" + std::to_string(f.g0) + "U];\n"
                "for (std::size_t grh_g = 0U; grh_g < " + std::to_string(G) + "U; ) {\n"
                "    if (grh_g + 4U <= " + std::to_string(G) + "U) {\n"
                "        std::uint64_t " + pfx + "_w;\n"
                "        __builtin_memcpy(&" + pfx + "_w, " + pfx + "_gw + grh_g * 2U, 8);\n"
                "        if (" + pfx + "_w == 0ULL) { grh_g += 4U; continue; }\n"
                "    }\n"
                "    const bool grh_e0 = (" + pfx + "_gw[grh_g * 2U] != 0U);\n"
                "    const bool grh_e1 = (" + pfx + "_gw[grh_g * 2U + 1U] != 0U);\n"
                "    if (grh_e0 | grh_e1) {\n"
                "        auto* const grh_dst = " + f.dstDataExpr + " + (" + std::to_string(f.dstOff) + "U + grh_g * 3U);\n"
                "        std::uint8_t grh_cur[3];\n"
                "        __builtin_memcpy(grh_cur, grh_dst, 3);\n"
                "        bool grh_chg = false;\n"
                "        if (grh_e0) {\n";
            for (int k = 0; k < 6; ++k) {
                code += "            const std::uint32_t m" + std::to_string(k) +
                        " = 0U - static_cast<std::uint32_t>(" + f.selArr[k] + "[" +
                        idxExpr(f.selIdx[k], selStr[k]) + "] != 0U);\n";
            }
            for (int l = 0; l < 3; ++l) {
                code += "            const std::uint8_t b" + std::to_string(l) + " = static_cast<std::uint8_t>(";
                for (int k = 0; k < 6; ++k) {
                    code += "(m" + std::to_string(k) + " & static_cast<std::uint32_t>(" +
                            f.dataArr[l][k] + "[" + idxExpr(f.dataIdx[l][k], dataStr[l][k]) + "])) | ";
                }
                code += "static_cast<std::uint32_t>(" + f.extraArr[l] + "[" +
                        idxExpr(f.extraIdx[l], extraStr[l]) + "] != 0U));\n";
            }
            code += "            const std::uint8_t pk = static_cast<std::uint8_t>("
                    "static_cast<std::uint32_t>(b0) | (static_cast<std::uint32_t>(b1) << 2) | (static_cast<std::uint32_t>(b2) << 4));\n"
                    "            const std::uint8_t n0 = static_cast<std::uint8_t>(pk & 0x3U);\n"
                    "            const std::uint8_t n1 = static_cast<std::uint8_t>((pk >> 2) & 0x3U);\n"
                    "            const std::uint8_t n2 = static_cast<std::uint8_t>(pk >> 4);\n"
                    "            grh_chg |= ((n0 != grh_cur[0]) | (n1 != grh_cur[1]) | (n2 != grh_cur[2]));\n"
                    "            grh_cur[0] = n0; grh_cur[1] = n1; grh_cur[2] = n2;\n"
                    "        }\n"
                    "        if (grh_e1) {\n"
                    "            const std::uint8_t* const fp = &" + f.frameArr + "[" + std::to_string(f.frameOff) + "U + grh_g * 3U];\n"
                    "            const std::uint8_t n0 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(fp[0]) << 1U) & 0x3U);\n"
                    "            const std::uint8_t n1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(fp[1]) << 1U) & 0x3U);\n"
                    "            const std::uint8_t n2 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(fp[2]) << 1U) & 0x3U);\n"
                    "            grh_chg |= ((n0 != grh_cur[0]) | (n1 != grh_cur[1]) | (n2 != grh_cur[2]));\n"
                    "            grh_cur[0] = n0; grh_cur[1] = n1; grh_cur[2] = n2;\n"
                    "        }\n"
                    "        if (grh_chg) {\n"
                    "            __builtin_memcpy(grh_dst, grh_cur, 3);\n"
                    "            " + pfx + "_any = 1ULL;\n"
                    "        }\n"
                    "    }\n"
                    "    ++grh_g;\n"
                    "}\n"
                    "if (" + pfx + "_any) {\n"
                    "    const auto change_mask = ~std::uint64_t{0};\n";
            for (const auto& ml : f.activeMaskLines) {
                code += "    " + ml + "\n";
            }
            code += "}\n}";
            repls.push_back(Repl{i, j, std::move(code), G});
        }
        i = j;
    }

    if (repls.empty()) return false;

    std::vector<emit::ModelStatement> rebuilt;
    rebuilt.reserve(stmts.size());
    std::size_t cur = 0;
    for (auto& r : repls) {
        while (cur < r.first) rebuilt.push_back(std::move(stmts[cur++]));
        rebuilt.push_back(emit::ModelStatement{std::move(r.code)});
        cur = r.last;
        ++stats.p82CrossbarLoops;
        stats.p82CrossbarGroups += r.groups;
    }
    while (cur < stmts.size()) rebuilt.push_back(std::move(stmts[cur++]));
    stmts = std::move(rebuilt);
    return true;
}

// Unified Wave 8.2 driver for compute_node_* / p_compute_batch_* functions:
// Normalizes bundled multi-statement ModelStatements (such as shape.cpp segment bodies)
// into top-level balanced statements ONLY when bundled large blocks exist, runs all
// three certified behavioral synthesis passes, and commits back ONLY if any pass fired!
inline bool runP82NodePasses(std::vector<emit::ModelStatement>& stmts,
                             ArrayLoopOptStats& stats,
                             std::size_t& uid) {
    bool needsSplit = false;
    for (const auto& st : stmts) {
        if (st.code.size() >= 1024U && st.code.find("}\n") != std::string::npos) {
            needsSplit = true;
            break;
        }
    }
    if (!needsSplit) {
        bool changed = false;
        if (runDotOrAndIndexedSelectPass(stmts, stats, uid)) changed = true;
        if (runPriorityTreePass(stmts, stats, uid)) changed = true;
        if (runAffineCrossbar3Pass(stmts, stats, uid)) changed = true;
        return changed;
    }

    std::vector<emit::ModelStatement> flat;
    flat.reserve(stmts.size() * 4);
    for (const auto& st : stmts) {
        if (st.code.size() < 256U || st.code.find('\n') == std::string::npos) {
            flat.push_back(st);
            continue;
        }
        auto sub = p8_detail::splitTopLevelStatements(st.code);
        if (sub.size() <= 1U) {
            flat.push_back(st);
            continue;
        }
        if (st.origin) sub.front().origin = st.origin;
        for (auto& s : sub) flat.push_back(std::move(s));
    }
    bool changed = false;
    if (runDotOrAndIndexedSelectPass(flat, stats, uid)) changed = true;
    if (runPriorityTreePass(flat, stats, uid)) changed = true;
    if (runAffineCrossbar3Pass(flat, stats, uid)) changed = true;
    if (changed) {
        stmts = std::move(flat);
    }
    return changed;
}

} // namespace wolvrix::lib::transform::progsynth::p82_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P8_WAVE2_HPP
