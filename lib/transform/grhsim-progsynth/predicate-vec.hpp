#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P8_WAVE1_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P8_WAVE1_HPP

#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/cost-model.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::progsynth::p8_detail {

inline std::string_view trimSv(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

inline bool isIdentChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

inline std::optional<std::uint64_t> parseUintLit(std::string_view sv) {
    sv = trimSv(sv);
    while (!sv.empty() && (sv.back() == 'U' || sv.back() == 'u' || sv.back() == 'L' || sv.back() == 'l'))
        sv.remove_suffix(1);
    if (sv.empty()) return std::nullopt;
    int base = 10;
    if (sv.size() > 2 && sv[0] == '0' && (sv[1] == 'x' || sv[1] == 'X')) {
        base = 16;
        sv.remove_prefix(2);
    }
    std::uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, base);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    return val;
}

inline std::string_view stripOuterParens(std::string_view sv) {
    sv = trimSv(sv);
    while (sv.size() >= 2 && sv.front() == '(' && sv.back() == ')') {
        int depth = 0;
        bool wrapsAll = true;
        for (std::size_t i = 0; i + 1 < sv.size(); ++i) {
            if (sv[i] == '(') ++depth;
            else if (sv[i] == ')') {
                --depth;
                if (depth == 0) { wrapsAll = false; break; }
            }
        }
        if (!wrapsAll) break;
        sv = trimSv(sv.substr(1, sv.size() - 2));
    }
    return sv;
}

inline std::string_view unwrapStaticCast(std::string_view sv) {
    sv = stripOuterParens(sv);
    while (sv.starts_with("static_cast<")) {
        const auto gt = sv.find(">(");
        if (gt == std::string_view::npos || sv.back() != ')') break;
        int depth = 0;
        bool wrapsAll = true;
        for (std::size_t i = gt + 1; i + 1 < sv.size(); ++i) {
            if (sv[i] == '(') ++depth;
            else if (sv[i] == ')') {
                --depth;
                if (depth == 0) { wrapsAll = false; break; }
            }
        }
        if (!wrapsAll) break;
        sv = stripOuterParens(sv.substr(gt + 2, sv.size() - gt - 3));
    }
    return sv;
}

inline std::vector<std::string_view> splitLinesTrimmed(std::string_view s) {
    std::vector<std::string_view> out;
    while (!s.empty()) {
        const auto nl = s.find('\n');
        const auto ln = trimSv(nl == std::string_view::npos ? s : s.substr(0, nl));
        s = (nl == std::string_view::npos) ? std::string_view{} : s.substr(nl + 1);
        if (!ln.empty()) out.push_back(ln);
    }
    return out;
}

// Split a multi-statement code string (such as a compute_shared_* ModelStatement)
// into balanced top-level statements/blocks so all P8 passes work uniformly across
// compute_node_*, p_compute_batch_*, and compute_shared* functions.
inline std::vector<emit::ModelStatement> splitTopLevelStatements(std::string_view code) {
    std::vector<emit::ModelStatement> out;
    std::string cur;
    int braceDepth = 0;
    std::string_view rem = code;
    while (!rem.empty()) {
        const auto nl = rem.find('\n');
        const auto rawLine = (nl == std::string_view::npos) ? rem : rem.substr(0, nl);
        rem = (nl == std::string_view::npos) ? std::string_view{} : rem.substr(nl + 1);
        const auto trimmed = trimSv(rawLine);
        if (trimmed.empty()) continue;

        bool inStr = false;
        bool inChr = false;
        for (std::size_t i = 0; i < trimmed.size(); ++i) {
            const char c = trimmed[i];
            if (c == '\\' && (inStr || inChr) && i + 1 < trimmed.size()) { ++i; continue; }
            if (c == '"' && !inChr) inStr = !inStr;
            else if (c == '\'' && !inStr) inChr = !inChr;
            else if (!inStr && !inChr) {
                if (c == '{') ++braceDepth;
                else if (c == '}') --braceDepth;
            }
        }

        if (!cur.empty()) cur.push_back('\n');
        cur.append(trimmed);
        if (braceDepth <= 0) {
            braceDepth = 0;
            out.push_back(emit::ModelStatement{std::move(cur)});
            cur.clear();
        }
    }
    if (!cur.empty()) out.push_back(emit::ModelStatement{std::move(cur)});
    return out;
}

inline std::string joinStatements(const std::vector<emit::ModelStatement>& stmts) {
    std::string out;
    std::size_t total = 0;
    for (const auto& s : stmts) total += s.code.size() + 1;
    out.reserve(total);
    for (const auto& s : stmts) {
        if (s.code.empty()) continue;
        out += s.code;
        out.push_back('\n');
    }
    return out;
}

// Count identifier occurrences across all statements (single linear scan).
inline std::unordered_map<std::string, std::size_t> countAllIdentifiers(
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
                const auto tok = s.substr(start, i - start);
                if (tok.starts_with("grh_")) {
                    ++counts[std::string(tok)];
                }
            } else {
                ++i;
            }
        }
    }
    return counts;
}

// Replace whole-word occurrences of `from` with `to` in `text`.
inline std::size_t replaceWholeToken(std::string& text, std::string_view from, std::string_view to) {
    if (from.empty()) return 0;
    std::size_t replaced = 0;
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        const bool leftOk = (pos == 0) || !isIdentChar(text[pos - 1]);
        const bool rightOk = (pos + from.size() == text.size()) || !isIdentChar(text[pos + from.size()]);
        if (leftOk && rightOk) {
            text.replace(pos, from.size(), to);
            pos += to.size();
            ++replaced;
        } else {
            pos += from.size();
        }
    }
    return replaced;
}

// Check whether `expr` is a pure read/arithmetic expression with no side effects or calls.
inline bool isPureSimpleExpr(std::string_view sv) {
    if (sv.empty()) return false;
    if (sv.find(';') != std::string_view::npos || sv.find('{') != std::string_view::npos ||
        sv.find('}') != std::string_view::npos || sv.find('?') != std::string_view::npos ||
        sv.find("Sync") != std::string_view::npos || sv.find("active_") != std::string_view::npos ||
        sv.find("grh_pending_") != std::string_view::npos || sv.find("grh_log_") != std::string_view::npos ||
        sv.find("dirty_words_") != std::string_view::npos || sv.find("grh_incoming_") != std::string_view::npos)
        return false;
    // Reject function calls (allow static_cast<...>( only).
    for (std::size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '(' && i > 0 && (isIdentChar(sv[i - 1]) || sv[i - 1] == '>')) {
            if (sv[i - 1] == '>') {
                // OK if part of `static_cast<...>(`, check backwards for `static_cast<`
                const auto lt = sv.rfind("static_cast<", i);
                if (lt == std::string_view::npos) return false;
            } else {
                return false;
            }
        }
    }
    return true;
}

// ============================================================================
// Affine byte-array reference parser:
//   grh_storage_111[23978]
//   grh_storage_0[static_cast<std::size_t>(p.f1) + 266504U]
//   grh_storage_0[static_cast<std::size_t>(p.f130 + 161122ULL)]
//   grh_state_58[26][static_cast<std::size_t>(p.f1)]
//   grh_state_58[26][static_cast<std::size_t>(p.f1) + 1U]
// ============================================================================
struct AffineByteRef {
    std::string arrayPrefix; // e.g. "grh_storage_0" or "grh_state_58[26]"
    std::string baseExpr;    // e.g. "" or "static_cast<std::size_t>(p.f1)" or "p.f130"
    bool wrapCast = false;   // true if form is `static_cast<std::size_t>(baseExpr + offULL)`
    std::uint64_t offset = 0;

    bool sameBase(const AffineByteRef& o) const {
        return arrayPrefix == o.arrayPrefix && baseExpr == o.baseExpr && wrapCast == o.wrapCast;
    }

    std::string emitPtrAt(std::uint64_t off) const {
        if (baseExpr.empty()) {
            return "&" + arrayPrefix + "[" + std::to_string(off) + "U]";
        }
        if (wrapCast) {
            return "&" + arrayPrefix + "[static_cast<std::size_t>(" + baseExpr + " + " +
                   std::to_string(off) + "ULL)]";
        }
        if (off == 0) {
            return "&" + arrayPrefix + "[" + baseExpr + "]";
        }
        return "&" + arrayPrefix + "[" + baseExpr + " + " + std::to_string(off) + "U]";
    }
};

inline std::optional<AffineByteRef> parseAffineByteRef(std::string_view sv) {
    sv = unwrapStaticCast(sv);
    if (!(sv.starts_with("grh_storage_") || sv.starts_with("grh_state_") ||
          sv.starts_with("grh_shadow_") || sv.starts_with("grh_ps_snap_")))
        return std::nullopt;
    if (sv.back() != ']') return std::nullopt;
    const auto lastLb = sv.rfind('[');
    if (lastLb == std::string_view::npos) return std::nullopt;

    AffineByteRef ref;
    ref.arrayPrefix = std::string(sv.substr(0, lastLb));
    // Verify prefix has valid array syntax (`grh_storage_<N>` or `grh_state_<N>` or `grh_state_<N>[<row>]`).
    if (ref.arrayPrefix.find(' ') != std::string::npos || ref.arrayPrefix.find('(') != std::string::npos)
        return std::nullopt;

    std::string_view idx = trimSv(sv.substr(lastLb + 1, sv.size() - lastLb - 2));
    if (idx.empty()) return std::nullopt;

    // Case 1: pure integer literal
    if (auto lit = parseUintLit(idx)) {
        ref.offset = *lit;
        return ref;
    }

    // Case 2: `<base> + <lit>` at top level
    if (const auto plus = idx.rfind(" + "); plus != std::string_view::npos) {
        const auto rhs = trimSv(idx.substr(plus + 3));
        if (auto lit = parseUintLit(rhs)) {
            const auto lhs = trimSv(idx.substr(0, plus));
            if (!lhs.empty() && lhs.find(';') == std::string_view::npos) {
                ref.baseExpr = std::string(lhs);
                ref.wrapCast = false;
                ref.offset = *lit;
                return ref;
            }
        }
    }

    // Case 3: `static_cast<std::size_t>(<base> + <lit>)`
    if (idx.starts_with("static_cast<std::size_t>(") && idx.back() == ')') {
        const auto inner = trimSv(idx.substr(25, idx.size() - 26));
        if (const auto plus = inner.rfind(" + "); plus != std::string_view::npos) {
            const auto rhs = trimSv(inner.substr(plus + 3));
            if (auto lit = parseUintLit(rhs)) {
                ref.baseExpr = std::string(trimSv(inner.substr(0, plus)));
                ref.wrapCast = true;
                ref.offset = *lit;
                return ref;
            }
        }
        // `static_cast<std::size_t>(p.f1)` with implicit + 0
        if (!inner.empty() && inner.find(' ') == std::string_view::npos) {
            ref.baseExpr = std::string(idx);
            ref.wrapCast = false;
            ref.offset = 0;
            return ref;
        }
    }

    return std::nullopt;
}

// ============================================================================
// Parsed Assembly Block (Single-word or Multiword _BitInt(W) with scalarActivityMask)
// ============================================================================
struct AssemblyTerm {
    std::string expr;         // raw inner expression inside static_cast<wordT>(<expr>)
    std::uint64_t effMask;    // exact bitmask of `static_cast<wordT>(expr)` that contributes to final result
    std::uint32_t bitOffset;  // wordOffset + localShift
    std::uint32_t localShift; // shift within intermediate word
};

struct ParsedAssembly {
    bool isWide = false;
    std::uint32_t wideBits = 0;
    std::uint32_t wordBits = 32; // 32 or 64
    std::string wordType;        // "std::uint32_t" or "std::uint64_t"
    std::string targetVar;
    std::uint64_t finalMask = 0; // valid when !isWide
    bool hasExplicitMask = false;
    std::vector<AssemblyTerm> terms;
};

inline std::uint64_t widthMask64(std::uint32_t bits) {
    if (bits == 0) return 0ULL;
    if (bits >= 64) return ~0ULL;
    return (1ULL << bits) - 1ULL;
}

inline std::optional<ParsedAssembly> parseAssemblyBlock(std::string_view code) {
    const auto lines = splitLinesTrimmed(code);
    if (lines.size() < 5) return std::nullopt;
    if (lines.front() != "{" || lines.back() != "}") return std::nullopt;

    ParsedAssembly pa;
    std::string asmVar;
    std::string wordVar;

    // Header line 1:
    //   Single-word: `std::uint32_t grh_c_assembly_X = 0;` or `std::uint64_t grh_vX = 0;`
    //   Wide:        `unsigned _BitInt(W) grh_c_assembly_X = 0;`
    std::string_view h1 = lines[1];
    std::size_t idx = 2;
    if (h1.starts_with("unsigned _BitInt(")) {
        const auto rp = h1.find(") ");
        if (rp == std::string_view::npos) return std::nullopt;
        const auto wOpt = parseUintLit(h1.substr(17, rp - 17));
        if (!wOpt || *wOpt < 32 || *wOpt > 65536) return std::nullopt;
        pa.isWide = true;
        pa.wideBits = static_cast<std::uint32_t>(*wOpt);
        pa.wordBits = 64;
        pa.wordType = "std::uint64_t";
        auto rest = trimSv(h1.substr(rp + 2));
        if (!rest.ends_with(" = 0;")) return std::nullopt;
        asmVar = std::string(trimSv(rest.substr(0, rest.size() - 5)));
        if (asmVar.empty() || idx >= lines.size() - 2) return std::nullopt;

        // Expect `std::uint64_t <wordVar> = 0;`
        auto h2 = lines[idx++];
        if (!h2.starts_with("std::uint64_t ") || !h2.ends_with(" = 0;")) return std::nullopt;
        wordVar = std::string(trimSv(h2.substr(14, h2.size() - 19)));
        if (wordVar.empty()) return std::nullopt;
    } else if (h1.starts_with("std::uint32_t ") || h1.starts_with("std::uint64_t ")) {
        pa.isWide = false;
        if (h1.starts_with("std::uint32_t ")) {
            pa.wordBits = 32;
            pa.wordType = "std::uint32_t";
            h1.remove_prefix(14);
        } else {
            pa.wordBits = 64;
            pa.wordType = "std::uint64_t";
            h1.remove_prefix(14);
        }
        if (!h1.ends_with(" = 0;")) return std::nullopt;
        asmVar = std::string(trimSv(h1.substr(0, h1.size() - 5)));
        wordVar = asmVar;
        if (asmVar.empty()) return std::nullopt;
    } else {
        return std::nullopt;
    }

    // Parse final assignment line `lines[lines.size() - 2]`:
    //   Single-word: `<target> = static_cast<std::uintN_t>(((<asmVar>) & 0x<M>ULL));`
    //                or `<target> = static_cast<std::uintN_t>(<asmVar>);`
    //   Wide:        `<target> = static_cast<unsigned _BitInt(W)>(<asmVar>);`
    const std::string_view finLine = lines[lines.size() - 2];
    const auto finEq = finLine.find(" = ");
    if (finEq == std::string_view::npos || !finLine.ends_with(";")) return std::nullopt;
    pa.targetVar = std::string(trimSv(finLine.substr(0, finEq)));
    if (pa.targetVar.empty() || !pa.targetVar.starts_with("grh_")) return std::nullopt;

    std::string_view finRhs = trimSv(finLine.substr(finEq + 3, finLine.size() - finEq - 4));
    std::uint32_t dstWidth = pa.isWide ? pa.wideBits : pa.wordBits;
    if (finRhs.starts_with("static_cast<std::uint8_t>(")) dstWidth = 8;
    else if (finRhs.starts_with("static_cast<std::uint16_t>(")) dstWidth = 16;
    else if (finRhs.starts_with("static_cast<std::uint32_t>(")) dstWidth = 32;
    else if (finRhs.starts_with("static_cast<std::uint64_t>(")) dstWidth = 64;
    else if (pa.isWide && finRhs.starts_with("static_cast<unsigned _BitInt(")) dstWidth = pa.wideBits;
    else return std::nullopt;

    std::string_view finInner = unwrapStaticCast(finRhs);
    if (!pa.isWide) {
        if (finInner == asmVar) {
            pa.finalMask = widthMask64(std::min(pa.wordBits, dstWidth));
            pa.hasExplicitMask = false;
        } else {
            const auto amp = finInner.rfind(" & ");
            if (amp == std::string_view::npos) return std::nullopt;
            const auto lhs = stripOuterParens(finInner.substr(0, amp));
            const auto rhs = stripOuterParens(finInner.substr(amp + 3));
            if (lhs != asmVar) return std::nullopt;
            const auto mOpt = parseUintLit(rhs);
            if (!mOpt) return std::nullopt;
            pa.finalMask = (*mOpt) & widthMask64(std::min(pa.wordBits, dstWidth));
            pa.hasExplicitMask = true;
        }
    } else {
        if (finInner != asmVar) return std::nullopt;
    }

    // Parse body lines `idx .. lines.size() - 3`:
    const std::string wordOrPrefix = wordVar + " |= static_cast<" + pa.wordType + ">(";
    const std::string wordResetLine = wordVar + " = 0;";
    const std::string wideCommitPrefix = asmVar + " |= static_cast<unsigned _BitInt(" +
                                         std::to_string(pa.wideBits) + ")>(";

    struct PendingTerm { std::string expr; std::uint32_t localShift; };
    std::vector<PendingTerm> curWordTerms;

    auto flushWideWord = [&](std::uint32_t wordOff) -> bool {
        if (wordOff >= pa.wideBits) {
            curWordTerms.clear();
            return true;
        }
        const std::uint32_t remBits = std::min<std::uint32_t>(64U, pa.wideBits - wordOff);
        const std::uint64_t wMask = widthMask64(remBits);
        for (auto& pt : curWordTerms) {
            if (pt.localShift >= 64U) continue;
            const std::uint64_t em = (wMask >> pt.localShift);
            if (em == 0ULL) continue;
            pa.terms.push_back(AssemblyTerm{std::move(pt.expr), em, wordOff + pt.localShift, pt.localShift});
        }
        curWordTerms.clear();
        return true;
    };

    for (std::size_t i = idx; i + 2 < lines.size(); ++i) {
        const std::string_view ln = lines[i];
        if (ln.starts_with(wordOrPrefix) && ln.ends_with(";")) {
            auto rest = ln.substr(wordOrPrefix.size(), ln.size() - wordOrPrefix.size() - 1);
            const auto shPos = rest.rfind(") << ");
            if (shPos == std::string_view::npos) return std::nullopt;
            const auto exprSv = trimSv(rest.substr(0, shPos));
            const auto shOpt = parseUintLit(rest.substr(shPos + 5));
            if (exprSv.empty() || !shOpt || *shOpt >= pa.wordBits) return std::nullopt;
            if (!isPureSimpleExpr(exprSv)) return std::nullopt;
            const auto sh = static_cast<std::uint32_t>(*shOpt);
            if (pa.isWide) {
                curWordTerms.push_back(PendingTerm{std::string(exprSv), sh});
            } else {
                const std::uint64_t em = (pa.finalMask >> sh) & widthMask64(pa.wordBits);
                if (em != 0ULL) {
                    pa.terms.push_back(AssemblyTerm{std::string(exprSv), em, sh, sh});
                }
            }
        } else if (pa.isWide && ln == wordResetLine) {
            if (!curWordTerms.empty()) return std::nullopt; // uncommitted word!
        } else if (pa.isWide && ln.starts_with(wideCommitPrefix) && ln.ends_with(";")) {
            auto rest = ln.substr(wideCommitPrefix.size(), ln.size() - wideCommitPrefix.size() - 1);
            const auto shPos = rest.rfind(") << ");
            if (shPos == std::string_view::npos) return std::nullopt;
            const auto argSv = trimSv(rest.substr(0, shPos));
            const auto offOpt = parseUintLit(rest.substr(shPos + 5));
            if (!offOpt || *offOpt > pa.wideBits) return std::nullopt;
            // Whitelist identity `scalarActivityMask(<wordVar>)` or direct `<wordVar>`.
            const std::string expectedMasked = "scalarActivityMask(" + wordVar + ")";
            if (argSv != wordVar && argSv != expectedMasked) return std::nullopt;
            flushWideWord(static_cast<std::uint32_t>(*offOpt));
        } else {
            return std::nullopt;
        }
    }
    if (pa.isWide && !curWordTerms.empty()) return std::nullopt;
    if (pa.terms.empty()) return std::nullopt;
    return pa;
}

// ============================================================================
// P8E-1b: Affine Predicate-Vector Lifting (`compute_shared_788`, `64T 82493`,
// `p_compute_batch_*`) — Inline AVX2 `vector_size(32)` + SSE + scalar tail.
// Zero `<immintrin.h>`, zero `%zmm`, zero EVEX/AVX-512VL, 100% PROT_NONE-safe
// and 100% bit-exact for ALL arbitrary `0..255` byte values!
// ============================================================================
struct ByteAndDef {
    std::string lhs;
    AffineByteRef mem;
    std::string invMask; // empty if direct mem ref
};

inline std::optional<ByteAndDef> parseByteAndDef(std::string_view code) {
    code = trimSv(code);
    if (!code.ends_with(";")) return std::nullopt;
    code.remove_suffix(1);
    const auto eq = code.find(" = ");
    if (eq == std::string_view::npos) return std::nullopt;
    const auto lhs = trimSv(code.substr(0, eq));
    if (!lhs.starts_with("grh_")) return std::nullopt;
    auto rhs = trimSv(code.substr(eq + 3));
    if (!rhs.starts_with("static_cast<std::uint8_t>(")) return std::nullopt;
    rhs = unwrapStaticCast(rhs);
    const auto amp = rhs.find(" & ");
    if (amp == std::string_view::npos) return std::nullopt;
    const auto a = unwrapStaticCast(rhs.substr(0, amp));
    const auto b = unwrapStaticCast(rhs.substr(amp + 3));
    if (auto refA = parseAffineByteRef(a)) {
        if (isPureSimpleExpr(b) && b.find('[') == std::string_view::npos)
            return ByteAndDef{std::string(lhs), std::move(*refA), std::string(b)};
    }
    if (auto refB = parseAffineByteRef(b)) {
        if (isPureSimpleExpr(a) && a.find('[') == std::string_view::npos)
            return ByteAndDef{std::string(lhs), std::move(*refB), std::string(a)};
    }
    return std::nullopt;
}

inline std::optional<std::pair<std::string, AffineByteRef>> parseSimpleByteLoad(std::string_view code) {
    code = trimSv(code);
    if (!code.ends_with(";")) return std::nullopt;
    code.remove_suffix(1);
    const auto eq = code.find(" = ");
    if (eq == std::string_view::npos) return std::nullopt;
    const auto lhs = trimSv(code.substr(0, eq));
    if (!lhs.starts_with("grh_")) return std::nullopt;
    const auto rhs = trimSv(code.substr(eq + 3));
    if (!rhs.starts_with("static_cast<std::uint8_t>(")) return std::nullopt;
    const auto ref = parseAffineByteRef(rhs);
    if (!ref) return std::nullopt;
    return std::make_pair(std::string(lhs), *ref);
}

inline bool runAffinePredicateVecPass(
    std::vector<emit::ModelStatement>& stmts,
    ArrayLoopOptStats& stats,
    std::size_t& uid) {
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_P8_VECTOR_NZ", true)) return false;
    if (stmts.size() < 24) return false;

    const auto idCounts = countAllIdentifiers(stmts);

    // Pre-scan simple top-level `grh_vK = static_cast<std::uint8_t>(grh_state_X[...]);` loads
    // with their definition statement index, rejecting non-unique definitions!
    std::unordered_map<std::string, std::pair<AffineByteRef, std::size_t>> simpleLoads;
    std::unordered_map<std::string, std::size_t> loadDefCounts;
    for (std::size_t si = 0; si < stmts.size(); ++si) {
        const auto& st = stmts[si];
        if (st.code.find('\n') != std::string::npos) continue;
        if (auto ld = parseSimpleByteLoad(st.code)) {
            const std::size_t c = ++loadDefCounts[ld->first];
            if (c == 1U) {
                simpleLoads.emplace(std::move(ld->first), std::make_pair(std::move(ld->second), si));
            } else {
                simpleLoads.erase(ld->first);
            }
        }
    }

    struct BulkRow {
        std::size_t startStmt = 0;
        std::size_t endStmt = 0; // exclusive
        std::uint32_t laneIdx = 0;
        std::string bulkDeclStmt; // non-empty only if `std::uint8_t grh_bulk_values[N];` appeared inside row 0
        std::optional<AffineByteRef> guardVec;
        std::size_t guardDefStmt = 0;
        struct Col {
            AffineByteRef mem;
            std::string invMask;
            std::uint8_t effMask = 0xffU;
        };
        std::vector<Col> cols;
        std::vector<std::string> internalVars; // vars defined & consumed purely within this row
    };

    // Parse a single `grh_bulk_values[lane]` row ending at statement `bulkIdx`.
    // Returns BulkRow if the row matches Shape A (`788`) or Shape B (`82493`).
    auto tryParseBulkRow = [&](std::size_t bulkIdx) -> std::optional<BulkRow> {
        const std::string_view bLine = trimSv(stmts[bulkIdx].code);
        if (!bLine.starts_with("grh_bulk_values[") || !bLine.ends_with(";")) return std::nullopt;
        const auto rb = bLine.find("] = ");
        if (rb == std::string_view::npos) return std::nullopt;
        const auto laneOpt = parseUintLit(bLine.substr(16, rb - 16));
        if (!laneOpt) return std::nullopt;

        std::string_view bRhs = trimSv(bLine.substr(rb + 4, bLine.size() - rb - 5));
        if (!bRhs.starts_with("static_cast<std::uint8_t>(")) return std::nullopt;
        bRhs = unwrapStaticCast(bRhs);

        // Optional `std::uint8_t grh_bulk_values[N];` immediately preceding `bulkIdx`
        std::size_t cur = bulkIdx;
        std::string bulkDecl;
        if (cur > 0) {
            const auto prev = trimSv(stmts[cur - 1].code);
            if (prev.starts_with("std::uint8_t grh_bulk_values[") && prev.ends_with("];")) {
                bulkDecl = std::string(prev);
                --cur;
            }
        }
        if (cur == 0) return std::nullopt;

        BulkRow row;
        row.laneIdx = static_cast<std::uint32_t>(*laneOpt);
        row.endStmt = bulkIdx + 1;
        row.bulkDeclStmt = std::move(bulkDecl);

        // Two forms of `bRhs`:
        //   Form 1 (`82493`): `<asmTarget> != 0`
        //   Form 2 (`788`):   `static_cast<std::uint32_t>(<gVar>) & static_cast<std::uint32_t>(<nzVar>)`
        std::string asmTarget;
        if (bRhs.ends_with(" != 0")) {
            asmTarget = std::string(trimSv(bRhs.substr(0, bRhs.size() - 5)));
        } else if (const auto amp = bRhs.find(" & "); amp != std::string_view::npos) {
            const auto a = std::string(unwrapStaticCast(bRhs.substr(0, amp)));
            const auto b = std::string(unwrapStaticCast(bRhs.substr(amp + 3)));
            // Check preceding statement `cur - 1` for `<nzVar> = static_cast<std::uint8_t>((<asmTarget> != 0));`
            const auto nzLine = trimSv(stmts[cur - 1].code);
            constexpr std::string_view kNzEq = " = static_cast<std::uint8_t>((";
            constexpr std::string_view kNzEnd = " != 0));";
            const auto nzEq = nzLine.find(kNzEq);
            if (nzEq == std::string_view::npos || !nzLine.ends_with(kNzEnd)) return std::nullopt;
            const auto nzVar = std::string(trimSv(nzLine.substr(0, nzEq)));
            const auto tVar = std::string(trimSv(nzLine.substr(
                nzEq + kNzEq.size(), nzLine.size() - nzEq - kNzEq.size() - kNzEnd.size())));
            std::string gVar;
            if (nzVar == b) gVar = a;
            else if (nzVar == a) gVar = b;
            else return std::nullopt;
            // `nzVar` must ONLY be defined here & used in `bulkIdx` (plus optional decl = <= 3 total tokens).
            const auto itNz = idCounts.find(nzVar);
            if (itNz == idCounts.end() || itNz->second > 3) return std::nullopt;
            const auto itG = simpleLoads.find(gVar);
            if (itG == simpleLoads.end() || itG->second.second >= bulkIdx) return std::nullopt;
            row.guardVec = itG->second.first;
            row.guardDefStmt = itG->second.second;
            row.internalVars.push_back(nzVar);
            asmTarget = std::move(tVar);
            --cur;
        } else {
            return std::nullopt;
        }

        if (cur == 0 || asmTarget.empty()) return std::nullopt;
        // `asmTarget` must ONLY be defined in the assembly & used once (plus optional decl = <= 3 total tokens).
        const auto itT = idCounts.find(asmTarget);
        if (itT == idCounts.end() || itT->second > 3) return std::nullopt;

        // Parse the assembly block at `cur - 1`
        const auto asmOpt = parseAssemblyBlock(stmts[cur - 1].code);
        if (!asmOpt || asmOpt->isWide || asmOpt->targetVar != asmTarget || asmOpt->terms.size() < 4)
            return std::nullopt;
        row.internalVars.push_back(asmTarget);
        --cur;

        // Check if assembly terms are direct `AffineByteRef`s (`788`) OR preceded by `K` `ByteAndDef`s (`82493`).
        bool allDirect = true;
        for (const auto& t : asmOpt->terms) {
            if (!parseAffineByteRef(t.expr).has_value()) { allDirect = false; break; }
        }
        if (allDirect) {
            row.startStmt = cur;
            row.cols.reserve(asmOpt->terms.size());
            for (const auto& t : asmOpt->terms) {
                auto ref = parseAffineByteRef(t.expr);
                if (!ref) return std::nullopt;
                const auto em = static_cast<std::uint8_t>(t.effMask & 0xffULL);
                if (em == 0U) continue;
                row.cols.push_back(BulkRow::Col{std::move(*ref), {}, em});
            }
            return row.cols.size() >= 4 ? std::optional<BulkRow>(std::move(row)) : std::nullopt;
        }

        // Shape B (`82493`): collect preceding `ByteAndDef` statements for every term.
        const std::size_t K = asmOpt->terms.size();
        if (cur < K) return std::nullopt;
        std::unordered_map<std::string, ByteAndDef> defMap;
        defMap.reserve(K * 2);
        for (std::size_t p = cur - K; p < cur; ++p) {
            auto d = parseByteAndDef(stmts[p].code);
            if (!d) return std::nullopt;
            const auto itD = idCounts.find(d->lhs);
            if (itD == idCounts.end() || itD->second > 3) return std::nullopt;
            row.internalVars.push_back(d->lhs);
            defMap.emplace(d->lhs, std::move(*d));
        }
        row.cols.reserve(K);
        for (const auto& t : asmOpt->terms) {
            const auto it = defMap.find(t.expr);
            if (it == defMap.end()) return std::nullopt;
            const auto em = static_cast<std::uint8_t>(t.effMask & 0xffULL);
            if (em == 0U) continue;
            row.cols.push_back(BulkRow::Col{it->second.mem, it->second.invMask, em});
        }
        row.startStmt = cur - K;
        return row.cols.size() >= 4 ? std::optional<BulkRow>(std::move(row)) : std::nullopt;
    };

    // Scan for contiguous runs of `N >= 16` matching BulkRows (`laneIdx = 0, 1, ..., N-1`).
    struct Replacement {
        std::size_t firstStmt;
        std::size_t lastStmt; // exclusive
        std::string code;
        std::size_t lanes;
    };
    std::vector<Replacement> repls;

    std::size_t i = 0;
    while (i < stmts.size()) {
        if (!trimSv(stmts[i].code).starts_with("grh_bulk_values[")) { ++i; continue; }
        auto r0 = tryParseBulkRow(i);
        if (!r0) { ++i; continue; }

        std::vector<BulkRow> run;
        run.push_back(std::move(*r0));
        std::size_t nextBulk = i + 1;

        while (nextBulk < stmts.size()) {
            // Find next `grh_bulk_values[` statement cleanly adjoining `run.back().endStmt`.
            std::size_t scan = run.back().endStmt;
            const std::size_t maxSpan = run.back().cols.size() + 6;
            std::optional<BulkRow> rNext;
            for (std::size_t k = scan; k < stmts.size() && k <= scan + maxSpan; ++k) {
                if (trimSv(stmts[k].code).starts_with("grh_bulk_values[")) {
                    rNext = tryParseBulkRow(k);
                    break;
                }
            }
            if (!rNext) break;
            const auto& prev = run.back();
            if (rNext->startStmt != prev.endStmt) break;
            if (rNext->laneIdx != prev.laneIdx + 1U) break;
            if (rNext->cols.size() != prev.cols.size()) break;
            if (rNext->guardVec.has_value() != prev.guardVec.has_value()) break;
            if (rNext->guardVec.has_value()) {
                if (!rNext->guardVec->sameBase(*prev.guardVec) ||
                    rNext->guardVec->offset != prev.guardVec->offset + 1ULL)
                    break;
            }
            bool colsMatch = true;
            for (std::size_t c = 0; c < prev.cols.size(); ++c) {
                if (!rNext->cols[c].mem.sameBase(prev.cols[c].mem) ||
                    rNext->cols[c].mem.offset != prev.cols[c].mem.offset + 1ULL ||
                    rNext->cols[c].invMask != prev.cols[c].invMask ||
                    rNext->cols[c].effMask != prev.cols[c].effMask) {
                    colsMatch = false;
                    break;
                }
            }
            if (!colsMatch) break;
            nextBulk = rNext->endStmt;
            run.push_back(std::move(*rNext));
        }

        if (run.size() >= 16) {
            // Soundness: if guardVec reloads captured guard arrays, prove zero intervening writes
            // between the earliest guard definition and the start of the bulk block!
            bool guardClean = true;
            if (run.front().guardVec.has_value()) {
                std::size_t minGuardDef = run.front().startStmt;
                for (const auto& r : run) minGuardDef = std::min(minGuardDef, r.guardDefStmt);
                const std::string& gBase = run.front().guardVec->arrayPrefix;
                for (std::size_t k = minGuardDef + 1U; k < run.back().endStmt; ++k) {
                    const auto& c = stmts[k].code;
                    if (c.find("memcpy(") != std::string::npos ||
                        c.find("memset(") != std::string::npos ||
                        c.find("grh_progsynth_") != std::string::npos ||
                        c.find("_dpic_") != std::string::npos) {
                        if (c.find(gBase) != std::string::npos || c.find("_dpic_") != std::string::npos) {
                            guardClean = false;
                            break;
                        }
                    }
                    if (c.find(gBase) != std::string::npos &&
                        (c.find("] = ") != std::string::npos || c.find("] |= ") != std::string::npos ||
                         c.find("] &= ") != std::string::npos || c.find("] ^= ") != std::string::npos)) {
                        guardClean = false;
                        break;
                    }
                }
            }
            if (!guardClean) {
                i = run.back().endStmt;
                continue;
            }
            const auto& f = run.front();
            const std::size_t N = run.size();
            const std::size_t K = f.cols.size();
            const std::size_t id = uid++;
            const std::string pfx = "grh_ps_vnz_" + std::to_string(id);

            std::string code;
            if (!f.bulkDeclStmt.empty()) code += f.bulkDeclStmt + "\n";
            code += "{\n";
            code += "using " + pfx + "_v32 = std::uint8_t __attribute__((vector_size(32)));\n";
            code += "using " + pfx + "_v16 = std::uint8_t __attribute__((vector_size(16)));\n";
            code += "auto " + pfx + "_ld32 = [](const std::uint8_t* p) -> " + pfx + "_v32 { " +
                    pfx + "_v32 v; __builtin_memcpy(&v, p, 32); return v; };\n";
            code += "auto " + pfx + "_ld16 = [](const std::uint8_t* p) -> " + pfx + "_v16 { " +
                    pfx + "_v16 v; __builtin_memcpy(&v, p, 16); return v; };\n";

            for (std::size_t c = 0; c < K; ++c) {
                code += "const std::uint8_t* const __restrict__ " + pfx + "_s" + std::to_string(c) +
                        " = " + f.cols[c].mem.emitPtrAt(f.cols[c].mem.offset) + ";\n";
                if (!f.cols[c].invMask.empty()) {
                    code += "const std::uint8_t " + pfx + "_m" + std::to_string(c) +
                            " = static_cast<std::uint8_t>(static_cast<std::uint8_t>(" +
                            f.cols[c].invMask + ") & static_cast<std::uint8_t>(" +
                            std::to_string(static_cast<unsigned>(f.cols[c].effMask)) + "U));\n";
                }
            }
            if (f.guardVec.has_value()) {
                code += "const std::uint8_t* const __restrict__ " + pfx + "_g = " +
                        f.guardVec->emitPtrAt(f.guardVec->offset) + ";\n";
            }

            auto emitMaskedLoad = [&](const char* ldName, std::size_t c, const char* idxName) -> std::string {
                std::string expr = std::string(ldName) + "(" + pfx + "_s" + std::to_string(c) + " + " + idxName + ")";
                if (!f.cols[c].invMask.empty()) {
                    return "(" + expr + " & " + pfx + "_m" + std::to_string(c) + ")";
                }
                if (f.cols[c].effMask != 0xffU) {
                    return "(" + expr + " & static_cast<std::uint8_t>(" +
                           std::to_string(static_cast<unsigned>(f.cols[c].effMask)) + "U))";
                }
                return expr;
            };

            const std::size_t vec32End = (N / 32U) * 32U;
            const std::size_t vec16End = ((N - vec32End) >= 16U) ? (vec32End + 16U) : vec32End;
            const std::string ld32Name = pfx + "_ld32";
            const std::string ld16Name = pfx + "_ld16";

            if (vec32End > 0) {
                code += "for (std::size_t " + pfx + "_j = 0; " + pfx + "_j < " +
                        std::to_string(vec32End) + "U; " + pfx + "_j += 32U) {\n";
                code += "    " + pfx + "_v32 a0 = " + emitMaskedLoad(ld32Name.c_str(), 0, (pfx + "_j").c_str()) + ";\n";
                code += "    " + pfx + "_v32 a1 = " + emitMaskedLoad(ld32Name.c_str(), 1, (pfx + "_j").c_str()) + ";\n";
                for (std::size_t c = 2; c < K; ++c) {
                    code += "    " + std::string((c & 1U) ? "a1" : "a0") + " |= " +
                            emitMaskedLoad(ld32Name.c_str(), c, (pfx + "_j").c_str()) + ";\n";
                }
                code += "    const " + pfx + "_v32 acc = a0 | a1;\n";
                code += "    const " + pfx + "_v32 z{};\n";
                code += "    const auto cmp = (acc != z);\n";
                code += "    " + pfx + "_v32 nz;\n";
                code += "    __builtin_memcpy(&nz, &cmp, 32);\n";
                if (f.guardVec.has_value()) {
                    code += "    nz = (nz & static_cast<std::uint8_t>(1U)) & " + ld32Name + "(" + pfx + "_g + " + pfx + "_j);\n";
                } else {
                    code += "    nz = (nz & static_cast<std::uint8_t>(1U));\n";
                }
                code += "    __builtin_memcpy(&grh_bulk_values[" + std::to_string(f.laneIdx) + "U + " + pfx + "_j], &nz, 32);\n";
                code += "}\n";
            }
            if (vec16End > vec32End) {
                const std::string jLit = std::to_string(vec32End) + "U";
                code += "{\n";
                code += "    " + pfx + "_v16 a0 = " + emitMaskedLoad(ld16Name.c_str(), 0, jLit.c_str()) + ";\n";
                code += "    " + pfx + "_v16 a1 = " + emitMaskedLoad(ld16Name.c_str(), 1, jLit.c_str()) + ";\n";
                for (std::size_t c = 2; c < K; ++c) {
                    code += "    " + std::string((c & 1U) ? "a1" : "a0") + " |= " +
                            emitMaskedLoad(ld16Name.c_str(), c, jLit.c_str()) + ";\n";
                }
                code += "    const " + pfx + "_v16 acc = a0 | a1;\n";
                code += "    const " + pfx + "_v16 z{};\n";
                code += "    const auto cmp = (acc != z);\n";
                code += "    " + pfx + "_v16 nz;\n";
                code += "    __builtin_memcpy(&nz, &cmp, 16);\n";
                if (f.guardVec.has_value()) {
                    code += "    nz = (nz & static_cast<std::uint8_t>(1U)) & " + ld16Name + "(" + pfx + "_g + " + jLit + ");\n";
                } else {
                    code += "    nz = (nz & static_cast<std::uint8_t>(1U));\n";
                }
                code += "    __builtin_memcpy(&grh_bulk_values[" + std::to_string(f.laneIdx + vec32End) + "U], &nz, 16);\n";
                code += "}\n";
            }
            if (vec16End < N) {
                code += "for (std::size_t " + pfx + "_j = " + std::to_string(vec16End) + "U; " +
                        pfx + "_j < " + std::to_string(N) + "U; ++" + pfx + "_j) {\n";
                code += "    std::uint8_t acc = 0U;\n";
                for (std::size_t c = 0; c < K; ++c) {
                    if (!f.cols[c].invMask.empty()) {
                        code += "    acc |= static_cast<std::uint8_t>(" + pfx + "_s" + std::to_string(c) +
                                "[" + pfx + "_j] & " + pfx + "_m" + std::to_string(c) + ");\n";
                    } else if (f.cols[c].effMask != 0xffU) {
                        code += "    acc |= static_cast<std::uint8_t>(" + pfx + "_s" + std::to_string(c) +
                                "[" + pfx + "_j] & " + std::to_string(static_cast<unsigned>(f.cols[c].effMask)) + "U);\n";
                    } else {
                        code += "    acc |= " + pfx + "_s" + std::to_string(c) + "[" + pfx + "_j];\n";
                    }
                }
                if (f.guardVec.has_value()) {
                    code += "    grh_bulk_values[" + std::to_string(f.laneIdx) + "U + " + pfx +
                            "_j] = static_cast<std::uint8_t>(static_cast<std::uint8_t>(acc != 0U) & " +
                            pfx + "_g[" + pfx + "_j]);\n";
                } else {
                    code += "    grh_bulk_values[" + std::to_string(f.laneIdx) + "U + " + pfx +
                            "_j] = static_cast<std::uint8_t>(acc != 0U);\n";
                }
                code += "}\n";
            }
            code += "}";

            repls.push_back(Replacement{run.front().startStmt, run.back().endStmt, std::move(code), N});
            i = run.back().endStmt;
        } else {
            i = run.back().endStmt;
        }
    }

    if (repls.empty()) return false;

    std::vector<emit::ModelStatement> rebuilt;
    rebuilt.reserve(stmts.size());
    std::size_t cur = 0;
    for (auto& r : repls) {
        while (cur < r.firstStmt) rebuilt.push_back(std::move(stmts[cur++]));
        rebuilt.push_back(emit::ModelStatement{std::move(r.code)});
        cur = r.lastStmt;
        ++stats.p8VecNzRuns;
        stats.p8VecNzLanes += r.lanes;
    }
    while (cur < stmts.size()) rebuilt.push_back(std::move(stmts[cur++]));
    stmts = std::move(rebuilt);
    return true;
}

// ============================================================================
// P8E-1a: Shift-Free Single-Word & Multiword `_BitInt` Predicate Reduction.
// Eliminates `A = (OR_i (x_i << s_i)) & M` when `<target>` is ONLY consumed in
// `(<target> != 0)` or `(<target> == 0)` (exact effective masks `m_i` for ALL
// arbitrary unsigned inputs, zero canonical-boolean assumptions!).
// ============================================================================
inline bool runShiftFreePredicatePass(
    std::vector<emit::ModelStatement>& stmts,
    ArrayLoopOptStats& stats,
    std::size_t& uid) {
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_P8_PREDICATE", true)) return false;
    if (stmts.size() < 2) return false;

    // Build occurrence index per `grh_` identifier: list of statement indices where it appears.
    std::unordered_map<std::string, std::vector<std::size_t>> idRefs;
    idRefs.reserve(stmts.size() * 2 + 64);
    for (std::size_t si = 0; si < stmts.size(); ++si) {
        const std::string_view s = stmts[si].code;
        std::size_t i = 0;
        while (i < s.size()) {
            const char c = s[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                const std::size_t start = i++;
                while (i < s.size() && isIdentChar(s[i])) ++i;
                const auto tok = s.substr(start, i - start);
                if (tok.starts_with("grh_")) {
                    auto& vec = idRefs[std::string(tok)];
                    if (vec.empty() || vec.back() != si) vec.push_back(si);
                }
            } else {
                ++i;
            }
        }
    }

    auto countTokInStr = [](std::string_view text, std::string_view tok) -> std::size_t {
        std::size_t cnt = 0, pos = 0;
        while ((pos = text.find(tok, pos)) != std::string_view::npos) {
            const bool l = (pos == 0) || !isIdentChar(text[pos - 1]);
            const bool r = (pos + tok.size() == text.size()) || !isIdentChar(text[pos + tok.size()]);
            if (l && r) ++cnt;
            pos += tok.size();
        }
        return cnt;
    };

    bool anyChanged = false;
    std::vector<bool> deleteStmt(stmts.size(), false);

    for (std::size_t si = 0; si < stmts.size(); ++si) {
        if (deleteStmt[si]) continue;
        const std::string_view code = stmts[si].code;
        if (code.size() < 120 || code.front() != '{') continue;
        if (code.find(" |= static_cast<") == std::string_view::npos) continue;

        const auto paOpt = parseAssemblyBlock(code);
        if (!paOpt) continue;
        const auto& pa = *paOpt;
        if (!pa.isWide && pa.terms.size() < 6) continue;
        if (pa.isWide && (pa.wideBits < 32 || pa.terms.size() < 4)) continue;

        const auto itRefs = idRefs.find(pa.targetVar);
        if (itRefs == idRefs.end()) continue;
        const auto& refs = itRefs->second;

        // Classify all statements referencing `pa.targetVar`:
        // Must have:
        //   - 0 or 1 pure decl `<type> <targetVar>{};` before `si`
        //   - `si` itself (exactly 1 occurrence of `targetVar`, namely the assignment)
        //   - exactly 1 use statement `useIdx > si` (with exact occurrence count 1!)
        std::optional<std::size_t> declIdx;
        std::optional<std::size_t> useIdx;
        bool refsValid = true;
        for (std::size_t r : refs) {
            if (r == si) {
                if (countTokInStr(stmts[r].code, pa.targetVar) != 1) { refsValid = false; break; }
            } else if (r < si) {
                const auto trimmed = trimSv(stmts[r].code);
                if (!declIdx && trimmed.ends_with(pa.targetVar + "{};") &&
                    trimmed.find('\n') == std::string_view::npos &&
                    countTokInStr(trimmed, pa.targetVar) == 1) {
                    declIdx = r;
                } else {
                    refsValid = false;
                    break;
                }
            } else {
                if (useIdx || countTokInStr(stmts[r].code, pa.targetVar) != 1) {
                    refsValid = false;
                    break;
                }
                useIdx = r;
            }
        }
        if (!refsValid || !useIdx) continue;

        // Verify the unique use in `stmts[*useIdx]` is strictly `(<targetVar> != 0)` or `(<targetVar> == 0)`.
        std::string& useCode = stmts[*useIdx].code;
        const std::string patNe = "(" + pa.targetVar + " != 0)";
        const std::string patEq = "(" + pa.targetVar + " == 0)";
        bool isEqZero = false;
        std::size_t usePos = useCode.find(patNe);
        if (usePos == std::string::npos) {
            usePos = useCode.find(patEq);
            if (usePos == std::string::npos) continue;
            isEqZero = true;
        }

        // Emit shift-free 4-way ILP OR-reduction at statement `si` (exact original evaluation point!).
        const std::size_t id = uid++;
        const std::string nzVar = "grh_ps_nz_" + std::to_string(id);
        const std::uint64_t fullWordMask = widthMask64(pa.wordBits);

        std::string repl;
        repl.reserve(pa.terms.size() * 48 + 256);
        repl += "const bool " + nzVar + " = [&]() -> bool {\n";
        repl += "    " + pa.wordType + " a0 = 0, a1 = 0, a2 = 0, a3 = 0;\n";
        for (std::size_t t = 0; t < pa.terms.size(); ++t) {
            const auto& term = pa.terms[t];
            const char* accName = (t & 3U) == 0 ? "a0" : (t & 3U) == 1 ? "a1" : (t & 3U) == 2 ? "a2" : "a3";
            if (term.effMask == fullWordMask) {
                repl += "    " + std::string(accName) + " |= static_cast<" + pa.wordType + ">(" +
                        term.expr + ");\n";
            } else {
                char hexBuf[32];
                std::snprintf(hexBuf, sizeof(hexBuf), "0x%llxULL",
                              static_cast<unsigned long long>(term.effMask));
                repl += "    " + std::string(accName) + " |= (static_cast<" + pa.wordType + ">(" +
                        term.expr + ") & static_cast<" + pa.wordType + ">(" + hexBuf + "));\n";
            }
        }
        repl += "    return (((a0 | a1) | (a2 | a3)) != 0);\n";
        repl += "}();";

        stmts[si].code = std::move(repl);
        const std::string& pat = isEqZero ? patEq : patNe;
        const std::string sub = isEqZero ? ("(!" + nzVar + ")") : ("(" + nzVar + ")");
        useCode.replace(usePos, pat.size(), sub);

        if (declIdx) deleteStmt[*declIdx] = true;

        if (pa.isWide) ++stats.p8PredWide;
        else ++stats.p8PredSingle;
        stats.p8PredTerms += pa.terms.size();
        anyChanged = true;
    }

    if (anyChanged) {
        std::vector<emit::ModelStatement> compact;
        compact.reserve(stmts.size());
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            if (!deleteStmt[i]) compact.push_back(std::move(stmts[i]));
        }
        stmts = std::move(compact);
    }
    return anyChanged;
}

// ============================================================================
// P8E-2: Sparse Structured State-Write Synthesis (`compute_node_57621` +
// `p_compute_batch_*` repeated-enable LocalInPlace RMW blocks).
//   - Tier 1: Affine Sparse Enable-Scanned Loop (`57621` class: M >= 8 enables,
//     contiguous uint8_t `grh_storage_<N>[enBase + j]`, K affine LocalInPlace
//     `grh_state_*` writes per enable -> 8B `ctzll >> 3` + byte-clear scan,
//     100% safe for arbitrary `0..255` non-canonical bytes + PROT_NONE tail!).
//   - Tier 2: Repeated-Enable Guard Hoisting (K >= 4 consecutive LocalInPlace
//     RMW blocks sharing ONE `const bool` enable -> `if (en) { ... }`).
//   - STRICT HierStateCut safety: LocalInPlace `grh_state_*` ONLY; NEVER
//     touches `grh_pending_*`, `grh_log_*`, `dirty_words_*`, or non-pure RHS!
// ============================================================================
struct ParsedRmwBlock {
    enum class Kind : std::uint8_t { CellAlias, DirectState, LocalNext };
    Kind kind = Kind::CellAlias;
    std::string enVar;
    std::string cellLhs;   // e.g. `grh_state_30[1][0]`, `grh_state_0[11747]`, or `grh_next_46850`
    std::string valExpr;   // RHS of `const auto grh_val = ...;`
    std::string nextType;  // e.g. `std::uint8_t`
    std::string chgVar;    // empty if no `chg |= ...;` line
};

inline std::optional<ParsedRmwBlock> parseLocalInPlaceRmw(std::string_view code) {
    const auto lines = splitLinesTrimmed(code);
    if (lines.size() < 5 || lines.size() > 8) return std::nullopt;
    if (lines.front() != "{" || lines.back() != "}") return std::nullopt;

    // L1: `const bool grh_en = static_cast<bool>(<enVar>);`
    constexpr std::string_view kEnPfx = "const bool grh_en = static_cast<bool>(";
    constexpr std::string_view kEnSfx = ");";
    std::string_view l1 = lines[1];
    if (!l1.starts_with(kEnPfx) || !l1.ends_with(kEnSfx))
        return std::nullopt;
    const auto enVar = trimSv(l1.substr(kEnPfx.size(), l1.size() - kEnPfx.size() - kEnSfx.size()));
    if (enVar.empty() || !isPureSimpleExpr(enVar)) return std::nullopt;
    // Require `enVar` to be a simple local identifier (already sampled into `const bool grh_write_enabled_*`).
    for (char c : enVar) if (!isIdentChar(c)) return std::nullopt;

    // Shape 3 (5 lines): Local candidate register `grh_next_*` update (zero aliasing / zero export hazard!):
    //   {
    //   const bool grh_en = static_cast<bool>(<enVar>);
    //   const auto grh_val = <valExpr>;
    //   grh_next_X = static_cast<<T>>(__builtin_unpredictable(grh_en) ? grh_val : grh_next_X);
    //   }
    if (lines.size() == 5) {
        std::string_view l2 = lines[2];
        if (!l2.starts_with("const auto grh_val = ") || !l2.ends_with(";")) return std::nullopt;
        const auto valExpr = trimSv(l2.substr(21, l2.size() - 22));
        if (!isPureSimpleExpr(valExpr)) return std::nullopt;

        std::string_view l3 = lines[3];
        const auto eq = l3.find(" = static_cast<");
        if (eq == std::string_view::npos) return std::nullopt;
        const auto lhs = trimSv(l3.substr(0, eq));
        if (!lhs.starts_with("grh_next_")) return std::nullopt;
        for (char c : lhs) if (!isIdentChar(c)) return std::nullopt;
        const auto gt = l3.find(">(", eq + 15);
        if (gt == std::string_view::npos) return std::nullopt;
        const auto nextType = l3.substr(eq + 15, gt - (eq + 15));
        const std::string expectedTail = "__builtin_unpredictable(grh_en) ? grh_val : " + std::string(lhs) + ");";
        if (l3.substr(gt + 2) != expectedTail) return std::nullopt;
        return ParsedRmwBlock{ParsedRmwBlock::Kind::LocalNext, std::string(enVar), std::string(lhs),
                              std::string(valExpr), std::string(nextType), {}};
    }

    // Shape 2 (6 or 7 lines): Direct `grh_state_*` RMW without `auto& cell =`:
    //   {
    //   const bool grh_en = static_cast<bool>(<enVar>);
    //   const auto grh_val = <valExpr>;
    //   const auto next = static_cast<<T>>(__builtin_unpredictable(grh_en) ? grh_val : <stateLhs>);
    //   [<chgVar> |= static_cast<std::uint8_t>(next != <stateLhs>);]
    //   <stateLhs> = next;
    //   }
    if ((lines.size() == 6 || lines.size() == 7) && lines[2].starts_with("const auto grh_val = ")) {
        std::string_view l2 = lines[2];
        if (!l2.ends_with(";")) return std::nullopt;
        const auto valExpr = trimSv(l2.substr(21, l2.size() - 22));
        if (!isPureSimpleExpr(valExpr)) return std::nullopt;

        const std::size_t storeIdx = (lines.size() == 7) ? 5 : 4;
        std::string_view storeLn = lines[storeIdx];
        if (!storeLn.ends_with(" = next;")) return std::nullopt;
        const auto stateLhs = trimSv(storeLn.substr(0, storeLn.size() - 8));
        if (!stateLhs.starts_with("grh_state_")) return std::nullopt;
        if (stateLhs.find("grh_pending_") != std::string_view::npos ||
            stateLhs.find("grh_log_") != std::string_view::npos ||
            stateLhs.find("dirty_words_") != std::string_view::npos)
            return std::nullopt;

        std::string_view l3 = lines[3];
        if (!l3.starts_with("const auto next = static_cast<")) return std::nullopt;
        const auto gt = l3.find(">(");
        if (gt == std::string_view::npos) return std::nullopt;
        const auto nextType = l3.substr(30, gt - 30);
        const std::string expectedTail = "__builtin_unpredictable(grh_en) ? grh_val : " + std::string(stateLhs) + ");";
        if (l3.substr(gt + 2) != expectedTail) return std::nullopt;

        std::string chgVar;
        if (lines.size() == 7) {
            std::string_view l4 = lines[4];
            const std::string expectedChg = " |= static_cast<std::uint8_t>(next != " + std::string(stateLhs) + ");";
            const auto orEq = l4.find(expectedChg);
            if (orEq == std::string_view::npos || orEq + expectedChg.size() != l4.size()) return std::nullopt;
            chgVar = std::string(trimSv(l4.substr(0, orEq)));
            if (chgVar.empty()) return std::nullopt;
        }
        return ParsedRmwBlock{ParsedRmwBlock::Kind::DirectState, std::string(enVar), std::string(stateLhs),
                              std::string(valExpr), std::string(nextType), std::move(chgVar)};
    }

    // Shape 1 (7 or 8 lines): `auto& cell = grh_state_...;` RMW block.
    if (lines.size() != 7 && lines.size() != 8) return std::nullopt;

    // L2: `auto& cell = grh_state_...;`
    std::string_view l2 = lines[2];
    if (!l2.starts_with("auto& cell = ") || !l2.ends_with(";")) return std::nullopt;
    const auto cellLhs = trimSv(l2.substr(13, l2.size() - 14));
    if (!cellLhs.starts_with("grh_state_")) return std::nullopt;
    if (cellLhs.find("grh_pending_") != std::string_view::npos ||
        cellLhs.find("grh_log_") != std::string_view::npos ||
        cellLhs.find("dirty_words_") != std::string_view::npos)
        return std::nullopt;

    // L3: `const auto grh_val = <valExpr>;`
    std::string_view l3 = lines[3];
    if (!l3.starts_with("const auto grh_val = ") || !l3.ends_with(";")) return std::nullopt;
    const auto valExpr = trimSv(l3.substr(21, l3.size() - 22));
    if (!isPureSimpleExpr(valExpr)) return std::nullopt;

    // L4: `const auto next = static_cast<<T>>(__builtin_unpredictable(grh_en) ? grh_val : cell);`
    std::string_view l4 = lines[4];
    if (!l4.starts_with("const auto next = static_cast<")) return std::nullopt;
    const auto gt = l4.find(">(");
    if (gt == std::string_view::npos) return std::nullopt;
    const auto nextType = l4.substr(30, gt - 30);
    if (l4.substr(gt + 2) != "__builtin_unpredictable(grh_en) ? grh_val : cell);")
        return std::nullopt;

    std::string chgVar;
    std::size_t storeIdx = 5;
    if (lines.size() == 8) {
        std::string_view l5 = lines[5];
        const auto orEq = l5.find(" |= static_cast<std::uint8_t>(next != cell);");
        if (orEq == std::string_view::npos || orEq + 44 != l5.size()) return std::nullopt;
        chgVar = std::string(trimSv(l5.substr(0, orEq)));
        if (chgVar.empty()) return std::nullopt;
        storeIdx = 6;
    }
    if (lines[storeIdx] != "cell = next;") return std::nullopt;

    return ParsedRmwBlock{ParsedRmwBlock::Kind::CellAlias, std::string(enVar), std::string(cellLhs),
                          std::string(valExpr), std::string(nextType), std::move(chgVar)};
}

// Parse `const bool <enVar> = (<enPool>[<enIdx>] != 0);`
struct ParsedEnableDef {
    std::string enVar;
    std::string enPool; // must be `grh_storage_<N>` (uint8_t)
    std::uint64_t enIdx = 0;
};

inline std::optional<ParsedEnableDef> parseStorageEnableDef(std::string_view code) {
    code = trimSv(code);
    if (!code.starts_with("const bool ") || !code.ends_with(" != 0);")) return std::nullopt;
    const auto eq = code.find(" = (");
    if (eq == std::string_view::npos) return std::nullopt;
    const auto enVar = trimSv(code.substr(11, eq - 11));
    const auto memExpr = trimSv(code.substr(eq + 4, code.size() - eq - 11));
    if (!memExpr.starts_with("grh_storage_") || memExpr.back() != ']') return std::nullopt;
    const auto lb = memExpr.find('[');
    if (lb == std::string_view::npos) return std::nullopt;
    const auto idxOpt = parseUintLit(memExpr.substr(lb + 1, memExpr.size() - lb - 2));
    if (!idxOpt) return std::nullopt;
    return ParsedEnableDef{std::string(enVar), std::string(memExpr.substr(0, lb)), *idxOpt};
}

// Parse affine state cell `grh_state_X[idx]` or `grh_state_X[row][idx]`
struct AffineCellRef {
    std::string prefix; // e.g. `grh_state_30[1]` or `grh_state_5`
    std::uint64_t idx = 0;
};

inline std::optional<AffineCellRef> parseAffineStateCell(std::string_view lhs) {
    if (!lhs.starts_with("grh_state_") || lhs.back() != ']') return std::nullopt;
    const auto lb = lhs.rfind('[');
    if (lb == std::string_view::npos) return std::nullopt;
    const auto idxOpt = parseUintLit(lhs.substr(lb + 1, lhs.size() - lb - 2));
    if (!idxOpt) return std::nullopt;
    return AffineCellRef{std::string(lhs.substr(0, lb)), *idxOpt};
}

// Parse affine masked storage val:
//   `static_cast<T>(static_cast<T>(((grh_storage_X[idx]) & 0xMULL)))`
//   or `static_cast<T>(grh_storage_X[idx])`
struct AffineValExpr {
    std::string srcPool; // strictly `grh_storage_<N>` (zero aliasing with `grh_state_*`!)
    std::uint64_t srcIdx = 0;
    std::optional<std::uint64_t> mask;
    std::string castType;
};

inline std::optional<AffineValExpr> parseAffineStorageVal(std::string_view valExpr, std::string_view nextType) {
    auto inner = unwrapStaticCast(valExpr);
    std::optional<std::uint64_t> mask;
    if (const auto amp = inner.rfind(" & "); amp != std::string_view::npos) {
        const auto mOpt = parseUintLit(stripOuterParens(inner.substr(amp + 3)));
        if (!mOpt) return std::nullopt;
        mask = *mOpt;
        inner = unwrapStaticCast(inner.substr(0, amp));
    }
    if (!inner.starts_with("grh_storage_") || inner.back() != ']') return std::nullopt;
    const auto lb = inner.find('[');
    if (lb == std::string_view::npos) return std::nullopt;
    const auto idxOpt = parseUintLit(inner.substr(lb + 1, inner.size() - lb - 2));
    if (!idxOpt) return std::nullopt;
    return AffineValExpr{std::string(inner.substr(0, lb)), *idxOpt, mask, std::string(nextType)};
}

inline bool runSparseStructuredWritePass(
    std::vector<emit::ModelStatement>& stmts,
    ArrayLoopOptStats& stats,
    std::size_t& uid) {
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_P8_SPARSE_WRITE", true)) return false;
    if (stmts.size() < 4) return false;

    const auto idCounts = countAllIdentifiers(stmts);

    // ---- Tier 1: Affine Sparse Enable-Scanned Loop (`57621` class) ----
    struct EnableGroup {
        std::size_t startStmt = 0;
        std::size_t endStmt = 0; // exclusive
        ParsedEnableDef en;
        struct WriteItem {
            AffineCellRef dst;
            AffineValExpr val;
            std::string chgVar;
        };
        std::vector<WriteItem> writes;
    };

    auto tryParseEnableGroup = [&](std::size_t i) -> std::optional<EnableGroup> {
        const std::string_view raw = trimSv(stmts[i].code);
        std::string_view enLine = raw;
        std::string_view bundledRmw;
        if (const auto nl = raw.find('\n'); nl != std::string_view::npos) {
            enLine = trimSv(raw.substr(0, nl));
            bundledRmw = trimSv(raw.substr(nl + 1));
        }
        auto enOpt = parseStorageEnableDef(enLine);
        if (!enOpt) return std::nullopt;
        EnableGroup grp;
        grp.startStmt = i;
        grp.en = std::move(*enOpt);
        if (!bundledRmw.empty()) {
            auto rmw = parseLocalInPlaceRmw(bundledRmw);
            if (!rmw || rmw->enVar != grp.en.enVar) return std::nullopt;
            auto dst = parseAffineStateCell(rmw->cellLhs);
            auto val = parseAffineStorageVal(rmw->valExpr, rmw->nextType);
            if (!dst || !val) return std::nullopt;
            grp.writes.push_back(EnableGroup::WriteItem{std::move(*dst), std::move(*val), std::move(rmw->chgVar)});
        }
        std::size_t j = i + 1;
        while (j < stmts.size()) {
            auto rmw = parseLocalInPlaceRmw(stmts[j].code);
            if (!rmw || rmw->enVar != grp.en.enVar) break;
            auto dst = parseAffineStateCell(rmw->cellLhs);
            auto val = parseAffineStorageVal(rmw->valExpr, rmw->nextType);
            if (!dst || !val) return std::nullopt;
            grp.writes.push_back(EnableGroup::WriteItem{std::move(*dst), std::move(*val), std::move(rmw->chgVar)});
            ++j;
        }
        if (grp.writes.empty()) return std::nullopt;
        // Verify `grp.en.enVar` is NOT referenced anywhere outside `[i .. j-1]`!
        const auto itCnt = idCounts.find(grp.en.enVar);
        if (itCnt == idCounts.end() || itCnt->second != 1U + grp.writes.size()) return std::nullopt;
        grp.endStmt = j;
        return grp;
    };

    bool anyChanged = false;
    {
        struct Repl { std::size_t first, last; std::string code; std::size_t groups; };
        std::vector<Repl> repls;
        std::size_t i = 0;
        while (i < stmts.size()) {
            auto g0 = tryParseEnableGroup(i);
            if (!g0) { ++i; continue; }
            std::vector<EnableGroup> run;
            run.push_back(std::move(*g0));
            std::vector<std::int64_t> dstStrides(run[0].writes.size(), 0);
            std::vector<std::int64_t> srcStrides(run[0].writes.size(), 0);
            bool stridesSet = false;

            while (run.back().endStmt < stmts.size()) {
                auto gN = tryParseEnableGroup(run.back().endStmt);
                if (!gN) break;
                const auto& prev = run.back();
                if (gN->en.enPool != prev.en.enPool || gN->en.enIdx != prev.en.enIdx + 1ULL) break;
                if (gN->writes.size() != prev.writes.size()) break;
                bool ok = true;
                for (std::size_t w = 0; w < prev.writes.size(); ++w) {
                    const auto& pw = prev.writes[w];
                    const auto& nw = gN->writes[w];
                    if (nw.dst.prefix != pw.dst.prefix || nw.val.srcPool != pw.val.srcPool ||
                        nw.val.mask != pw.val.mask || nw.val.castType != pw.val.castType ||
                        nw.chgVar != pw.chgVar) {
                        ok = false; break;
                    }
                    const std::int64_t ds = static_cast<std::int64_t>(nw.dst.idx) -
                                            static_cast<std::int64_t>(pw.dst.idx);
                    const std::int64_t ss = static_cast<std::int64_t>(nw.val.srcIdx) -
                                            static_cast<std::int64_t>(pw.val.srcIdx);
                    if (ds < 0 || ss < 0) { ok = false; break; }
                    if (!stridesSet) {
                        dstStrides[w] = ds;
                        srcStrides[w] = ss;
                    } else if (ds != dstStrides[w] || ss != srcStrides[w]) {
                        ok = false; break;
                    }
                }
                if (!ok) break;
                stridesSet = true;
                run.push_back(std::move(*gN));
            }

            if (run.size() >= 8) {
                const std::size_t M = run.size();
                const auto& f = run.front();
                const std::size_t id = uid++;
                const std::string pfx = "grh_ps_sw_" + std::to_string(id);

                std::string code;
                code += "{\n";
                code += "const auto " + pfx + "_do = [&](std::size_t grh_j) {\n";
                for (std::size_t w = 0; w < f.writes.size(); ++w) {
                    const auto& wi = f.writes[w];
                    const std::string dIdx = std::to_string(wi.dst.idx) + "U + grh_j * " +
                                             std::to_string(dstStrides[w]) + "U";
                    const std::string sIdx = std::to_string(wi.val.srcIdx) + "U + grh_j * " +
                                             std::to_string(srcStrides[w]) + "U";
                    code += "    {\n";
                    code += "        auto& cell = " + wi.dst.prefix + "[" + dIdx + "];\n";
                    if (wi.val.mask) {
                        char hexBuf[32];
                        std::snprintf(hexBuf, sizeof(hexBuf), "0x%llxULL",
                                      static_cast<unsigned long long>(*wi.val.mask));
                        code += "        const auto grh_val = static_cast<" + wi.val.castType + ">((" +
                                wi.val.srcPool + "[" + sIdx + "]) & " + hexBuf + ");\n";
                    } else {
                        code += "        const auto grh_val = static_cast<" + wi.val.castType + ">(" +
                                wi.val.srcPool + "[" + sIdx + "]);\n";
                    }
                    if (!wi.chgVar.empty()) {
                        code += "        " + wi.chgVar + " |= static_cast<std::uint8_t>(grh_val != cell);\n";
                    }
                    code += "        cell = grh_val;\n";
                    code += "    }\n";
                }
                code += "};\n";

                const std::size_t wordEnd = (M / 8U) * 8U;
                if (wordEnd > 0) {
                    code += "const std::uint8_t* const __restrict__ " + pfx + "_en = &" +
                            f.en.enPool + "[" + std::to_string(f.en.enIdx) + "U];\n";
                    code += "for (std::size_t grh_b = 0; grh_b < " + std::to_string(wordEnd) + "U; grh_b += 8U) {\n";
                    code += "    std::uint64_t grh_w = 0;\n";
                    code += "    __builtin_memcpy(&grh_w, " + pfx + "_en + grh_b, 8);\n";
                    code += "    while (grh_w != 0ULL) {\n";
                    code += "        const unsigned grh_byte = static_cast<unsigned>(__builtin_ctzll(grh_w)) >> 3U;\n";
                    code += "        grh_w &= ~(0xffULL << (grh_byte * 8U));\n";
                    code += "        " + pfx + "_do(grh_b + grh_byte);\n";
                    code += "    }\n";
                    code += "}\n";
                }
                if (wordEnd < M) {
                    code += "for (std::size_t grh_j = " + std::to_string(wordEnd) + "U; grh_j < " +
                            std::to_string(M) + "U; ++grh_j) {\n";
                    code += "    if (" + f.en.enPool + "[" + std::to_string(f.en.enIdx) + "U + grh_j] != 0) " +
                            pfx + "_do(grh_j);\n";
                    code += "}\n";
                }
                code += "}";

                repls.push_back(Repl{run.front().startStmt, run.back().endStmt, std::move(code), M});
                i = run.back().endStmt;
            } else {
                i = run.back().endStmt;
            }
        }
        if (!repls.empty()) {
            std::vector<emit::ModelStatement> rebuilt;
            rebuilt.reserve(stmts.size());
            std::size_t cur = 0;
            for (auto& r : repls) {
                while (cur < r.first) rebuilt.push_back(std::move(stmts[cur++]));
                rebuilt.push_back(emit::ModelStatement{std::move(r.code)});
                cur = r.last;
                ++stats.p8SparseWriteLoops;
                stats.p8SparseWriteGroups += r.groups;
            }
            while (cur < stmts.size()) rebuilt.push_back(std::move(stmts[cur++]));
            stmts = std::move(rebuilt);
            anyChanged = true;
        }
    }

    // ---- Tier 2: Repeated-Enable Guard Hoisting (`K >= 4` LocalInPlace RMW blocks sharing 1 enable) ----
    {
        struct Repl2 { std::size_t first, last; std::string code; std::size_t writes; };
        std::vector<Repl2> repls;
        std::size_t i = 0;
        while (i < stmts.size()) {
            std::string leadingPrefix;
            std::optional<ParsedRmwBlock> r0 = parseLocalInPlaceRmw(stmts[i].code);
            if (!r0) {
                // Support `partition/shape.cpp:3572` bundled `preparation + { RMW }` first statement!
                const std::string_view raw = trimSv(stmts[i].code);
                const auto bracePos = raw.find("\n{");
                if (bracePos != std::string_view::npos) {
                    const auto pfx = trimSv(raw.substr(0, bracePos));
                    const auto tail = trimSv(raw.substr(bracePos + 1));
                    // Only peel pure leading preparation lines (e.g. `const bool grh_write_enabled_K = ...;`)
                    // with zero braces/control flow so scope is 100% preserved.
                    if (!pfx.empty() && pfx.find('{') == std::string_view::npos &&
                        pfx.find('}') == std::string_view::npos &&
                        pfx.find("if ") == std::string_view::npos &&
                        pfx.find("if(") == std::string_view::npos) {
                        r0 = parseLocalInPlaceRmw(tail);
                        if (r0) leadingPrefix = std::string(pfx);
                    }
                }
            }
            if (!r0) { ++i; continue; }
            std::vector<ParsedRmwBlock> run;
            run.push_back(std::move(*r0));
            std::size_t j = i + 1;
            while (j < stmts.size()) {
                auto rN = parseLocalInPlaceRmw(stmts[j].code);
                if (!rN || rN->enVar != run[0].enVar) break;
                run.push_back(std::move(*rN));
                ++j;
            }
            if (run.size() >= 4) {
                std::string code;
                if (!leadingPrefix.empty()) code += leadingPrefix + "\n";
                code += "if (" + run[0].enVar + ") {\n";
                for (const auto& w : run) {
                    if (w.kind == ParsedRmwBlock::Kind::LocalNext) {
                        code += "    " + w.cellLhs + " = static_cast<" + w.nextType + ">(" + w.valExpr + ");\n";
                    } else {
                        code += "    {\n";
                        code += "        auto& cell = " + w.cellLhs + ";\n";
                        code += "        const auto grh_val = " + w.valExpr + ";\n";
                        if (!w.chgVar.empty()) {
                            code += "        " + w.chgVar + " |= static_cast<std::uint8_t>(grh_val != cell);\n";
                        }
                        code += "        cell = static_cast<" + w.nextType + ">(grh_val);\n";
                        code += "    }\n";
                    }
                }
                code += "}";
                repls.push_back(Repl2{i, j, std::move(code), run.size()});
            }
            i = j;
        }
        if (!repls.empty()) {
            std::vector<emit::ModelStatement> rebuilt;
            rebuilt.reserve(stmts.size());
            std::size_t cur = 0;
            for (auto& r : repls) {
                while (cur < r.first) rebuilt.push_back(std::move(stmts[cur++]));
                rebuilt.push_back(emit::ModelStatement{std::move(r.code)});
                cur = r.last;
                ++stats.p8GuardHoistGroups;
                stats.p8GuardHoistWrites += r.writes;
            }
            while (cur < stmts.size()) rebuilt.push_back(std::move(stmts[cur++]));
            stmts = std::move(rebuilt);
            anyChanged = true;
        }
    }

    return anyChanged;
}

} // namespace wolvrix::lib::transform::progsynth::p8_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P8_WAVE1_HPP
