#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P16_WAVE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P16_WAVE_HPP

#include "core/generation_options.hpp"
#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/p8-wave1.hpp"
#include "transform/grhsim-progsynth/p8-wave2.hpp"
#include "transform/grhsim-progsynth/p13-wave.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::progsynth::w16_detail {

using p8_detail::isIdentChar;
using p8_detail::parseUintLit;
using p8_detail::splitLinesTrimmed;
using p8_detail::stripOuterParens;
using p8_detail::trimSv;
using p8_detail::unwrapStaticCast;
using p82_detail::computeBraceDepths;
using p82_detail::isValidIdentSv;
using p13_detail::IndexedArrayRef;
using p13_detail::mergeStmtOrigins;
using p13_detail::parseP13ArrayRef;

inline int stmtBraceDelta(std::string_view sv) noexcept {
    int d = 0;
    bool inStr = false;
    bool inChr = false;
    for (std::size_t i = 0; i < sv.size(); ++i) {
        const char c = sv[i];
        if (c == '\\' && (inStr || inChr) && i + 1 < sv.size()) { ++i; continue; }
        if (c == '"' && !inChr) inStr = !inStr;
        else if (c == '\'' && !inStr) inChr = !inChr;
        else if (!inStr && !inChr) {
            if (c == '{') ++d;
            else if (c == '}') --d;
        }
    }
    return d;
}

inline bool isMemoryPrefix(std::string_view tok) noexcept {
    return tok.starts_with("grh_storage_") || tok.starts_with("grh_state_") ||
           tok.starts_with("grh_shadow_") || tok == "active_" || tok == "grh_incoming_" ||
           tok.starts_with("grh_bulk_") || tok == "frame" || tok.starts_with("frame.") ||
           tok.starts_with("grh_pending_") || tok.starts_with("grh_log_") ||
           tok.starts_with("grh_dirty_") || tok.starts_with("grh_locals_");
}

inline bool isAccumMaskPrefix(std::string_view tok) noexcept {
    return tok.starts_with("grh_active_mask_") || tok.starts_with("grh_chg_") ||
           tok.starts_with("grh_value_changed_");
}

// Track EVERY function-scoped `grh_*` local variable (including `grh_l_`, `grh_load_`,
// `grh_condition_`, `grh_ps_`, `grh_next_`, `grh_write_`, etc.) — never rely on a narrow
// prefix whitelist that could omit an emitted `const` decl!
inline bool isFunctionLocalPrefix(std::string_view tok) noexcept {
    if (!tok.starts_with("grh_")) return false;
    if (isMemoryPrefix(tok) || isAccumMaskPrefix(tok)) return false;
    if (tok == "grh_runtime" || tok.starts_with("grh_progsynth_") ||
        tok.starts_with("grh_c_assembly_") || tok.starts_with("grh_sh_") ||
        tok == "grh_en" || tok == "grh_val" || tok == "grh_cm" ||
        tok.starts_with("grh_backdoor_") || tok.starts_with("grh_waveform_") ||
        tok.starts_with("grh_cov_") || tok.starts_with("grh_dpi_")) {
        return false;
    }
    return true;
}

inline bool isUintTypeName(std::string_view ty) noexcept {
    return ty == "std::uint8_t" || ty == "uint8_t" ||
           ty == "std::uint16_t" || ty == "uint16_t" ||
           ty == "std::uint32_t" || ty == "uint32_t" ||
           ty == "std::uint64_t" || ty == "uint64_t";
}

// Unwrap ONLY outer parens and `static_cast<std::uint{8,16,32,64}_t>(...)`.
inline std::string_view unwrapUintCastW16(std::string_view sv) {
    sv = stripOuterParens(sv);
    while (sv.starts_with("static_cast<") && sv.back() == ')') {
        const auto gt = sv.find(">(");
        if (gt == std::string_view::npos) break;
        const auto ty = trimSv(sv.substr(12, gt - 12));
        if (!isUintTypeName(ty)) break;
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

// Parse an empty local declaration line `<type> <var>{};` or `<type> <var> = 0;`.
inline std::optional<std::string> parseEmptyDeclLine(std::string_view ln) {
    ln = trimSv(ln);
    std::string_view body;
    if (ln.ends_with("{};")) {
        body = trimSv(ln.substr(0, ln.size() - 3));
    } else if (ln.ends_with(" = 0;")) {
        body = trimSv(ln.substr(0, ln.size() - 5));
    } else {
        return std::nullopt;
    }
    const auto sp = body.rfind(' ');
    if (sp == std::string_view::npos) return std::nullopt;
    const auto ty = trimSv(body.substr(0, sp));
    const auto var = trimSv(body.substr(sp + 1));
    if (!isValidIdentSv(var)) return std::nullopt;
    if (!(ty.starts_with("std::uint") || ty.starts_with("uint") ||
          ty.starts_with("std::array<") || ty.starts_with("unsigned _BitInt(") ||
          ty == "bool")) {
        return std::nullopt;
    }
    if (!var.starts_with("grh_l_") && !var.starts_with("grh_sh_")) return std::nullopt;
    return std::string(var);
}

inline bool parseEmptyDeclStmt(std::string_view code, std::vector<std::string>& outVars) {
    const auto lines = splitLinesTrimmed(code);
    if (lines.empty()) return false;
    std::vector<std::string> vars;
    vars.reserve(lines.size());
    for (const auto ln : lines) {
        auto v = parseEmptyDeclLine(ln);
        if (!v) return false;
        vars.push_back(std::move(*v));
    }
    outVars = std::move(vars);
    return true;
}

// Check if a single publish notification line is 100% zero-idempotent when `change_bit == 0`
// (and `change_mask == 0`, `next == dst`).
inline bool isZeroIdempotentNotifyLine(std::string_view ln,
                                       bool& isOrByteCall,
                                       std::string* outAccumVar = nullptr) {
    isOrByteCall = false;
    ln = trimSv(ln);
    if (ln.empty()) return false;

    // 1. `...::orByte(<target>, <maskExpr>);`
    const auto orPos = ln.find("::orByte(");
    if (orPos != std::string_view::npos) {
        if (!ln.ends_with(");")) return false;
        const auto argsStart = orPos + 9;
        const auto comma = ln.find(',', argsStart);
        if (comma == std::string_view::npos) return false;
        const auto target = trimSv(ln.substr(argsStart, comma - argsStart));
        if (!(target.starts_with("active_[") || target.starts_with("grh_incoming_["))) return false;
        const auto val = trimSv(ln.substr(comma + 1, ln.size() - comma - 3));
        bool ok = false;
        if (val == "change_bit") {
            ok = true;
        } else if (val.starts_with("static_cast<std::uint8_t>(change_bit << ") && val.ends_with(")")) {
            const auto sh = trimSv(val.substr(40, val.size() - 41));
            ok = parseUintLit(sh).has_value();
        } else if (val.starts_with("static_cast<std::uint8_t>(-change_bit) & ")) {
            const auto m = trimSv(val.substr(41));
            ok = parseUintLit(m).has_value();
        } else if (val.starts_with("static_cast<std::uint8_t>(change_mask) & ")) {
            const auto m = trimSv(val.substr(41));
            ok = parseUintLit(m).has_value();
        } else if (val.starts_with("static_cast<std::uint8_t>(change_mask & ") && val.ends_with(")")) {
            const auto m = trimSv(val.substr(40, val.size() - 41));
            ok = parseUintLit(m).has_value();
        } else if (val.starts_with("(static_cast<std::uint8_t>(-change_bit) & ") && val.ends_with(")")) {
            const auto m = trimSv(val.substr(42, val.size() - 43));
            ok = parseUintLit(m).has_value();
        }
        if (ok) {
            isOrByteCall = true;
            return true;
        }
        return false;
    }

    // 2. `grh_active_mask_* |= ...;` or `grh_chg_* |= ...;`
    const auto pipeEq = ln.find(" |= ");
    if (pipeEq != std::string_view::npos && ln.ends_with(";")) {
        const auto lhs = trimSv(ln.substr(0, pipeEq));
        if (!isValidIdentSv(lhs) || !isAccumMaskPrefix(lhs)) return false;
        const auto rhs = trimSv(ln.substr(pipeEq + 4, ln.size() - pipeEq - 5));
        bool ok = false;
        if (rhs == "change_bit") {
            ok = true;
        } else if (rhs.starts_with("scalarActivityMask(change_mask & ") && rhs.ends_with(")")) {
            const auto m = trimSv(rhs.substr(33, rhs.size() - 34));
            ok = parseUintLit(m).has_value();
        } else if (rhs.starts_with("static_cast<") && rhs.ends_with(")")) {
            const auto gt = rhs.find(">(");
            if (gt != std::string_view::npos) {
                const auto inner = trimSv(rhs.substr(gt + 2, rhs.size() - gt - 3));
                if (inner == "change_bit") {
                    ok = true;
                } else if (inner.starts_with("change_bit << ")) {
                    ok = parseUintLit(trimSv(inner.substr(14))).has_value();
                } else if (inner.starts_with("next != ")) {
                    ok = true;
                }
            }
        } else if (rhs.starts_with("(change_mask & ") && rhs.ends_with(")")) {
            ok = parseUintLit(trimSv(rhs.substr(15, rhs.size() - 16))).has_value();
        }
        if (ok) {
            if (outAccumVar) *outAccumVar = std::string(lhs);
            return true;
        }
        return false;
    }

    return false;
}

// =============================================================================
// ENGINE 2 (`GRHSIM_W16_FANOUT_GUARD`): High-Fanout `change_bit` Publish Guard
//   Wraps unguarded `{ auto next = ...; change_bit = next ^ dst; ... >= K orByte(...) }`
//   blocks with `if (__builtin_expect(change_bit != 0U, 0)) { ... }` around
//   `change_mask`, `dst = next`, and all zero-idempotent notifications.
//   100% bit-exact for all `0..255` & non-canonical values, ZERO code duplication!
// =============================================================================
inline bool runHighFanoutPublishGuardPass(std::vector<emit::ModelStatement>& stmts,
                                          ArrayLoopOptStats& stats) {
    constexpr std::size_t minOrBytes = 6U;

    const auto depths = computeBraceDepths(stmts);
    bool anyChanged = false;

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        auto& st = stmts[i];
        if (st.code.size() < 256) continue;
        if (st.code.find("change_bit") == std::string::npos ||
            st.code.find("::orByte(") == std::string::npos)
            continue;
        if (st.code.find("if (") != std::string::npos ||
            st.code.find("if(") != std::string::npos)
            continue;
        if (stmtBraceDelta(st.code) != 0) continue;

        const auto lines = splitLinesTrimmed(st.code);
        if (lines.size() < minOrBytes + 5U) continue;
        if (lines.front() != "{" || lines.back() != "}") continue;

        // Line 1: `[const ]auto[&] next = ...;`
        const auto lNext = lines[1];
        if (!(lNext.starts_with("auto next = ") || lNext.starts_with("const auto next = ") ||
              lNext.starts_with("const auto& next = ")) || !lNext.ends_with(";"))
            continue;

        // Line 2: `const std::uint8_t change_bit = static_cast<std::uint8_t>(next ^ <dst>);`
        //      or `const std::uint8_t change_bit = static_cast<std::uint8_t>(next != <dst>);`
        auto lChg = lines[2];
        constexpr std::string_view kChgPfx = "const std::uint8_t change_bit = static_cast<std::uint8_t>(";
        if (!lChg.starts_with(kChgPfx) || !lChg.ends_with(");")) continue;
        auto cmpExpr = stripOuterParens(lChg.substr(kChgPfx.size(), lChg.size() - kChgPfx.size() - 2));
        std::string_view dstSv;
        if (cmpExpr.starts_with("next ^ ")) dstSv = trimSv(cmpExpr.substr(7));
        else if (cmpExpr.starts_with("next != ")) dstSv = trimSv(cmpExpr.substr(8));
        else continue;
        const auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/true);
        if (!dstRef || !dstRef->prefix.starts_with("grh_storage_")) continue;

        std::size_t cur = 3;
        // Optional `const auto change_mask = -static_cast<...>(change_bit);`
        if (cur < lines.size() - 1 && lines[cur].starts_with("const auto change_mask = -static_cast<") &&
            lines[cur].ends_with("(change_bit);")) {
            ++cur;
        }
        // Mandatory `<dst> = next;`
        const std::string expectStore = std::string(dstSv) + " = next;";
        if (cur >= lines.size() - 1 || lines[cur] != expectStore) continue;
        ++cur;

        // Every remaining line `[cur .. lines.size() - 2]` must be a verified zero-idempotent notify line.
        std::size_t orByteCount = 0;
        bool allValid = true;
        for (std::size_t k = cur; k + 1 < lines.size(); ++k) {
            bool isOrByte = false;
            if (!isZeroIdempotentNotifyLine(lines[k], isOrByte)) {
                allValid = false;
                break;
            }
            if (isOrByte) ++orByteCount;
        }
        if (!allValid || orByteCount < minOrBytes) continue;

        std::string rebuilt;
        rebuilt.reserve(st.code.size() + 64);
        rebuilt += "{\n";
        rebuilt.append(lines[1]); rebuilt.push_back('\n');
        rebuilt.append(lines[2]); rebuilt.push_back('\n');
        rebuilt += "if (__builtin_expect(change_bit != 0U, 0)) {\n";
        for (std::size_t k = 3; k + 1 < lines.size(); ++k) {
            rebuilt.append(lines[k]);
            rebuilt.push_back('\n');
        }
        rebuilt += "}\n}\n";
        st.code = std::move(rebuilt);
        ++stats.w16FanoutGuards;
        stats.w16FanoutOrBytes += orByteCount;
        anyChanged = true;
    }

    return anyChanged;
}

// =============================================================================
// Conservative Read/Write Footprint & Alias Analysis for Depth-0 Statements
// =============================================================================

struct MemFootprint {
    std::unordered_set<std::string> exact; // e.g. "grh_storage_98[6960]"
    std::unordered_set<std::string> wild;  // e.g. "grh_storage_98" (aliases all indices of this array)
    bool allMem = false;                   // unknown call / full barrier

    bool empty() const noexcept { return !allMem && exact.empty() && wild.empty(); }

    static std::string_view baseOf(std::string_view exactRef) noexcept {
        const auto lb = exactRef.find('[');
        return (lb == std::string_view::npos) ? exactRef : exactRef.substr(0, lb);
    }

    static std::string_view rootOf(std::string_view ref) noexcept {
        const auto b = baseOf(ref);
        const auto dot = b.find('.');
        return (dot == std::string_view::npos) ? b : b.substr(0, dot);
    }

    void addExact(const std::string& ref) { exact.insert(ref); }
    void addWild(const std::string& base) { wild.insert(base); }

    void mergeFrom(const MemFootprint& o) {
        if (o.allMem) allMem = true;
        for (const auto& e : o.exact) exact.insert(e);
        for (const auto& w : o.wild) wild.insert(w);
    }

    bool overlaps(const MemFootprint& o) const {
        if (empty() || o.empty()) return false;
        if (allMem || o.allMem) return true;
        for (const auto& w : wild) {
            if (o.wild.contains(w)) return true;
            const auto rw = rootOf(w);
            if (rw != w && o.wild.contains(std::string(rw))) return true;
        }
        for (const auto& ow : o.wild) {
            const auto rw = rootOf(ow);
            if (rw != ow && wild.contains(std::string(rw))) return true;
        }
        for (const auto& e : exact) {
            if (o.exact.contains(e)) return true;
            if (o.wild.contains(std::string(baseOf(e)))) return true;
            const auto re = rootOf(e);
            if (o.wild.contains(std::string(re))) return true;
        }
        for (const auto& e : o.exact) {
            if (wild.contains(std::string(baseOf(e)))) return true;
            const auto re = rootOf(e);
            if (wild.contains(std::string(re))) return true;
        }
        return false;
    }
};

struct StmtFootprint {
    bool balanced = false;
    bool isEmptyDecl = false;
    bool isPureLocalDef = false;
    bool isConstAutoDecl = false; // declares a new function-scope var (`const auto grh_load_X = ...`)
    bool hasOpaqueEffect = false; // DPI, control flow, loadByte/clearByte/storeByte, unknown calls
    std::size_t savedCost = 0;

    std::unordered_set<std::string> localReads;
    std::unordered_set<std::string> localWrites;
    std::vector<std::string> mixedTopDecls;        // empty decls bundled with exec stmts at depth 0
    std::unordered_set<std::string> accumOrWrites; // `grh_active_mask_* |=`, `grh_chg_* |=` (commuting OR!)
    std::unordered_set<std::string> accumHardOps;  // any non-`|=` read or write of `grh_active_mask_*`/`grh_chg_*`
    MemFootprint memReads;
    MemFootprint memWrites;
    bool writesSyncOrByte = false; // `::orByte(active_/grh_incoming_, ...)` (commuting with other `orByte`)
    bool readsOrClearsSync = false; // `loadByte`/`clearByte`/`storeByte` on `active_`/`grh_incoming_`
};

// Scan a C++ expression/fragment and record every `grh_*` / `active_` / `frame` token read.
inline void collectExprReads(std::string_view sv,
                             std::unordered_set<std::string>& localReads,
                             std::unordered_set<std::string>& accumHardOps,
                             MemFootprint& memReads) {
    std::size_t p = 0;
    while (p < sv.size()) {
        const char c = sv[p];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            const std::size_t s = p++;
            while (p < sv.size() && isIdentChar(sv[p])) ++p;
            // Skip struct/class member accesses (`frame.grh_condition_*`, `x.size()`, `x.data()`):
            if (s > 0 && sv[s - 1] == '.') continue;
            // Skip namespace qualifiers followed by `::`:
            if (p + 1 < sv.size() && sv[p] == ':' && sv[p + 1] == ':') continue;
            const auto tok = sv.substr(s, p - s);
            if (isFunctionLocalPrefix(tok)) {
                localReads.emplace(tok);
            } else if (isAccumMaskPrefix(tok)) {
                accumHardOps.emplace(tok);
            } else if (isMemoryPrefix(tok)) {
                // If address is taken (`&arr[idx]`) or `.data()` is called, this may access a multi-element slice
                // (e.g. `__builtin_memcpy(&sw_d, &grh_storage_3[82689], 8U)`), so ALWAYS mark wild!
                std::size_t prev = s;
                while (prev > 0 && std::isspace(static_cast<unsigned char>(sv[prev - 1]))) --prev;
                const bool addrTaken = (prev > 0 && sv[prev - 1] == '&' &&
                                        !(prev >= 2 && sv[prev - 2] == '&'));
                if (!addrTaken && p < sv.size() && sv[p] == '[') {
                    const auto rb = sv.find(']', p + 1);
                    if (rb != std::string_view::npos) {
                        const auto idxSv = trimSv(sv.substr(p + 1, rb - p - 1));
                        if (parseUintLit(idxSv)) {
                            std::size_t endPos = rb + 1;
                            if (endPos < sv.size() && sv[endPos] == '[') {
                                const auto rb2 = sv.find(']', endPos + 1);
                                if (rb2 != std::string_view::npos &&
                                    parseUintLit(trimSv(sv.substr(endPos + 1, rb2 - endPos - 1)))) {
                                    endPos = rb2 + 1;
                                } else {
                                    memReads.addWild(std::string(tok));
                                    continue;
                                }
                            }
                            if (endPos < sv.size() && sv[endPos] == '.' &&
                                sv.substr(endPos).starts_with(".data()")) {
                                memReads.addWild(std::string(tok));
                                p = endPos;
                                continue;
                            }
                            memReads.addExact(std::string(sv.substr(s, endPos - s)));
                            p = endPos;
                            continue;
                        }
                    }
                }
                memReads.addWild(std::string(tok));
            }
        } else {
            ++p;
        }
    }
}

inline void addMemRefToFootprint(std::string_view target, MemFootprint& fp) {
    target = trimSv(target);
    if (const auto ref = parseP13ArrayRef(target, /*allowFrame=*/true, /*allow2D=*/true)) {
        fp.addExact(ref->prefix + "[" + std::to_string(ref->index) + "]");
        return;
    }
    // Extract leading identifier as wild.
    std::size_t p = 0;
    while (p < target.size() && isIdentChar(target[p])) ++p;
    if (p > 0) fp.addWild(std::string(target.substr(0, p)));
    else fp.allMem = true;
}

inline bool hasForbiddenSideEffectTokens(std::string_view code) noexcept {
    static constexpr std::string_view kBad[] = {
        "return ", "return;", "goto ", "break;", "continue;", "throw ",
        "dpi_", "_dpic", "grh_dpi", "printf", "fprintf", "assert(", "abort(",
        "volatile", "asm(", "__asm"
    };
    for (const auto kw : kBad) {
        if (code.find(kw) != std::string_view::npos) return true;
    }
    return false;
}

// Find top-level assignment operator `=`, `|=`, `&=`, `^=`, `+=`, `-=` on a single line
// (skipping `==`, `!=`, `<=`, `>=`, inside parens/brackets/braces).
struct TopAssignSplit {
    std::string_view lhs;
    std::string_view op;
    std::string_view rhs;
};

inline std::optional<TopAssignSplit> splitLineAssign(std::string_view ln) {
    int par = 0, brk = 0, brc = 0;
    for (std::size_t i = 0; i < ln.size(); ++i) {
        const char c = ln[i];
        if (c == '(') ++par;
        else if (c == ')') --par;
        else if (c == '[') ++brk;
        else if (c == ']') --brk;
        else if (c == '{') ++brc;
        else if (c == '}') --brc;
        else if (par == 0 && brk == 0 && brc == 0 && c == '=') {
            if (i + 1 < ln.size() && ln[i + 1] == '=') { ++i; continue; }
            if (i > 0 && (ln[i - 1] == '!' || ln[i - 1] == '<' || ln[i - 1] == '>')) continue;
            std::size_t opStart = i;
            if (i > 0 && (ln[i - 1] == '|' || ln[i - 1] == '&' || ln[i - 1] == '^' ||
                          ln[i - 1] == '+' || ln[i - 1] == '-')) {
                opStart = i - 1;
            }
            auto rhs = trimSv(ln.substr(i + 1));
            if (rhs.ends_with(";")) rhs.remove_suffix(1);
            return TopAssignSplit{trimSv(ln.substr(0, opStart)), ln.substr(opStart, i - opStart + 1), trimSv(rhs)};
        }
    }
    return std::nullopt;
}

inline std::size_t estimateExprCost(std::string_view expr) noexcept {
    if (expr.find("std::array<") != std::string_view::npos) {
        std::size_t commas = 0;
        for (char c : expr) if (c == ',') ++commas;
        return std::min<std::size_t>(48U, std::max<std::size_t>(4U, commas / 2U));
    }
    std::size_t ops = 0;
    for (std::size_t i = 0; i < expr.size(); ++i) {
        const char c = expr[i];
        if (c == '&' || c == '|' || c == '^' || c == '+' || c == '-' || c == '~' || c == '?') {
            ++ops;
        } else if ((c == '<' || c == '>' || c == '=' || c == '!') && i + 1 < expr.size()) {
            const char n = expr[i + 1];
            if ((c == '<' && n == '<') || (c == '>' && n == '>') ||
                (c == '=' && n == '=') || (c == '!' && n == '=') ||
                (c == '<' && n == '=') || (c == '>' && n == '=')) {
                ++ops;
                ++i;
            }
        }
    }
    if (ops == 0) return 1U;
    return std::min<std::size_t>(12U, ops);
}

// Split a C++ statement body into atomic clauses so multi-statement lines
// (e.g. `const uint8_t sa[8] = {...}; __builtin_memcpy(&sw_s, sa, 8U);` or
// `if constexpr (...) { __builtin_memcpy(...); } else { ...; __builtin_memcpy(...); }`)
// never hide reads or writes behind another statement on the same line!
inline std::vector<std::string_view> splitAtomicClauses(std::string_view code) {
    std::vector<std::string_view> out;
    const auto rawLines = splitLinesTrimmed(code);
    for (const auto rawLn : rawLines) {
        if (rawLn.empty()) continue;
        if (rawLn.starts_with("#") || rawLn.starts_with("using ")) {
            out.push_back(rawLn);
            continue;
        }
        // Fast path: single-statement line with no embedded `;` or `{`/`}` block delimiters.
        std::size_t curStart = 0;
        int par = 0;
        int brk = 0;
        int initBrace = 0;
        bool inStr = false, inChr = false;
        auto flushChunk = [&](std::size_t endPos) {
            auto seg = trimSv(rawLn.substr(curStart, endPos - curStart));
            // Strip leading `else ` keywords cleanly so `else var = ...;` / `else memcpy(...);`
            // / `else if (...)` are NEVER parsed with `else` attached to LHS!
            while (seg.starts_with("else ") || seg.starts_with("else\t")) {
                out.push_back(seg.substr(0, 4));
                seg = trimSv(seg.substr(4));
            }
            if (!seg.empty()) out.push_back(seg);
        };
        for (std::size_t i = 0; i < rawLn.size(); ++i) {
            const char c = rawLn[i];
            if (c == '\\' && (inStr || inChr) && i + 1 < rawLn.size()) { ++i; continue; }
            if (c == '"' && !inChr) { inStr = !inStr; continue; }
            if (c == '\'' && !inStr) { inChr = !inChr; continue; }
            if (inStr || inChr) continue;
            if (c == '(') { ++par; continue; }
            if (c == ')') {
                if (par > 0) --par;
                // If this closes a top-level `if (...)` / `if constexpr (...)` / `for (...)` header
                // and there is more code on the SAME line without `{`, split right after `)`!
                if (par == 0 && brk == 0 && initBrace == 0) {
                    const auto head = trimSv(rawLn.substr(curStart, i + 1 - curStart));
                    auto headNoElse = head;
                    if (headNoElse.starts_with("else ") || headNoElse.starts_with("else\t")) {
                        headNoElse = trimSv(headNoElse.substr(4));
                    }
                    if (headNoElse.starts_with("if ") || headNoElse.starts_with("if(") ||
                        headNoElse.starts_with("for ") || headNoElse.starts_with("for(") ||
                        headNoElse.starts_with("while ") || headNoElse.starts_with("while(")) {
                        const auto rest = trimSv(rawLn.substr(i + 1));
                        if (!rest.empty() && rest != "{") {
                            flushChunk(i + 1);
                            curStart = i + 1;
                        }
                    }
                }
                continue;
            }
            if (c == '[') { ++brk; continue; }
            if (c == ']') { if (brk > 0) --brk; continue; }
            if (par == 0 && brk == 0) {
                if (c == '{') {
                    if (initBrace > 0) {
                        ++initBrace;
                    } else {
                        const auto before = trimSv(rawLn.substr(curStart, i - curStart));
                        // Detect initializer braces: `= {...}`, `std::array<...>{...}`, `var{};`
                        const bool isInit =
                            !before.empty() &&
                            (before.find('=') != std::string_view::npos ||
                             before.ends_with(">") ||
                             isIdentChar(before.back())) &&
                            !before.starts_with("else") &&
                            !(before.starts_with("if ") || before.starts_with("if(") ||
                              before.starts_with("for ") || before.starts_with("for("));
                        if (isInit) {
                            initBrace = 1;
                        } else {
                            flushChunk(i);
                            out.push_back(rawLn.substr(i, 1));
                            curStart = i + 1;
                        }
                    }
                } else if (c == '}') {
                    if (initBrace > 0) {
                        --initBrace;
                    } else {
                        flushChunk(i);
                        out.push_back(rawLn.substr(i, 1));
                        curStart = i + 1;
                    }
                } else if (c == ';' && initBrace == 0) {
                    flushChunk(i + 1);
                    curStart = i + 1;
                }
            }
        }
        if (curStart < rawLn.size()) flushChunk(rawLn.size());
    }
    return out;
}

inline StmtFootprint analyzeStatement(const emit::ModelStatement& st, int entryDepth) {
    StmtFootprint fp;
    if (st.code.empty()) return fp;
    if (entryDepth != 0 || stmtBraceDelta(st.code) != 0) {
        // Non-top-level or brace-unbalanced statements are full movement barriers and
        // must still record local variable reads so upstream SSA liveness is preserved.
        fp.hasOpaqueEffect = true;
        fp.memWrites.allMem = true;
        fp.memReads.allMem = true;
        collectExprReads(st.code, fp.localReads, fp.accumHardOps, fp.memReads);
        return fp;
    }
    fp.balanced = true;

    std::vector<std::string> emptyDecls;
    if (parseEmptyDeclStmt(st.code, emptyDecls)) {
        fp.isEmptyDecl = true;
        return fp;
    }

    if (hasForbiddenSideEffectTokens(st.code)) {
        fp.hasOpaqueEffect = true;
        fp.memWrites.allMem = true;
        fp.memReads.allMem = true;
        collectExprReads(st.code, fp.localReads, fp.accumHardOps, fp.memReads);
        return fp;
    }

    const auto rawLines = splitLinesTrimmed(st.code);
    if (rawLines.empty()) return fp;
    const auto clauses = splitAtomicClauses(st.code);
    if (clauses.empty()) return fp;

    // Track block-local aliases (`auto& cell = ...`) and block-declared variables inside `{ ... }`.
    std::unordered_map<std::string, std::string> refAliases;
    std::unordered_set<std::string> blockDeclaredVars;
    bool allLinesUnderstoodForPurity = true;
    bool isOuterBlock = (rawLines.front() == "{" && rawLines.back() == "}");
    std::size_t execLines = 0;

    // Helper: detect if a single clause contains an unrecognized non-pure function call.
    auto checkPureCallSafety = [](std::string_view ln) -> bool {
        for (std::size_t i = 0; i < ln.size(); ++i) {
            if (ln[i] != '(' || i == 0) continue;
            if (!isIdentChar(ln[i - 1])) continue;
            std::size_t s = i;
            while (s > 0 && isIdentChar(ln[s - 1])) --s;
            const auto fn = ln.substr(s, i - s);
            if (fn == "if" || fn == "constexpr" || fn == "for" || fn == "while" || fn == "switch" ||
                fn == "sizeof" || fn == "alignof" || fn == "decltype" ||
                fn == "static_cast" || fn == "reinterpret_cast" ||
                fn == "scalarActivityMask" || fn == "__builtin_unpredictable" ||
                fn == "__builtin_expect" || fn == "__builtin_bit_cast" ||
                fn == "__builtin_memcpy" || fn == "memcpy" || fn == "copy" ||
                fn == "data" || fn == "size" || fn == "begin" || fn == "end" ||
                fn == "min" || fn == "max" || fn == "_BitInt" ||
                fn.starts_with("__builtin_ia32_") || fn.starts_with("grh_progsynth_")) {
                continue;
            }
            return false;
        }
        return true;
    };

    // Explicit check that `prefix` before a declared identifier is a real C++ type/qualifier,
    // NEVER a control-flow keyword like `else` or an arbitrary expression!
    auto isTypeDeclPrefix = [](std::string_view pfx) -> bool {
        pfx = trimSv(pfx);
        if (pfx.empty()) return false;
        while (pfx.starts_with("[[maybe_unused]]")) {
            pfx = trimSv(pfx.substr(16));
        }
        if (pfx.starts_with("const ") || pfx.starts_with("constexpr ") ||
            pfx.starts_with("static ") || pfx.starts_with("auto") ||
            pfx.starts_with("bool") || pfx.starts_with("char") ||
            pfx.starts_with("unsigned") || pfx.starts_with("signed") ||
            pfx.starts_with("int") || pfx.starts_with("long") || pfx.starts_with("short") ||
            pfx.starts_with("std::") || pfx.starts_with("uint") ||
            pfx.starts_with("size_t") || pfx == "V" || pfx == "V16" || pfx == "V32" || pfx == "S16") {
            return true;
        }
        return false;
    };

    // Function-scoped variables that can NEVER be shadowed as block-local temporaries inside `{ ... }`.
    auto canBeBlockLocalVar = [](std::string_view v) -> bool {
        if (v.starts_with("grh_l_") || v.starts_with("grh_load_") ||
            v.starts_with("grh_condition_") || v.starts_with("grh_next_") ||
            v.starts_with("grh_write_")) {
            return false;
        }
        if (isMemoryPrefix(v) || isAccumMaskPrefix(v)) return false;
        return true;
    };

    for (auto ln : clauses) {
        if (ln == "{" || ln == "}" || ln == "} else {" || ln == "else {" || ln == "else") continue;
        while (ln.starts_with("else ") || ln.starts_with("else\t")) {
            ln = trimSv(ln.substr(4));
        }
        if (ln.empty() || ln == "{" || ln == "}") continue;
        if (ln.starts_with("#")) continue;
        if (ln.starts_with("using ")) continue;
        if (auto ed = parseEmptyDeclLine(ln)) {
            if (isOuterBlock && canBeBlockLocalVar(*ed)) {
                blockDeclaredVars.insert(std::move(*ed));
            } else {
                // Depth-0 empty decl bundled with executable code (e.g. segmented `stmts[0]`):
                // MUST NEVER move into an `if` block, while still recording `declaredAtTop`!
                fp.mixedTopDecls.push_back(std::move(*ed));
                allLinesUnderstoodForPurity = false;
                fp.hasOpaqueEffect = true;
            }
            continue;
        }

        ++execLines;

        // 1. Sync::orByte / orRun / loadByte / clearByte / storeByte
        if (ln.find("Sync") != std::string_view::npos || ln.find("::orByte(") != std::string_view::npos ||
            ln.find("::orRun") != std::string_view::npos ||
            ln.find("::clearByte(") != std::string_view::npos || ln.find("::loadByte(") != std::string_view::npos ||
            ln.find("::storeByte(") != std::string_view::npos) {
            allLinesUnderstoodForPurity = false;
            if (const auto orPos = ln.find("::orByte("); orPos != std::string_view::npos) {
                fp.writesSyncOrByte = true;
                const auto comma = ln.find(',', orPos + 9);
                if (comma != std::string_view::npos) {
                    const auto tgt = trimSv(ln.substr(orPos + 9, comma - (orPos + 9)));
                    addMemRefToFootprint(tgt, fp.memWrites);
                    collectExprReads(ln.substr(comma + 1), fp.localReads, fp.accumHardOps, fp.memReads);
                } else {
                    fp.hasOpaqueEffect = true;
                    fp.memWrites.allMem = true;
                }
            } else {
                fp.readsOrClearsSync = true;
                fp.hasOpaqueEffect = true;
                collectExprReads(ln, fp.localReads, fp.accumHardOps, fp.memReads);
                if (ln.find("clearByte") != std::string_view::npos ||
                    ln.find("storeByte") != std::string_view::npos ||
                    ln.find("orRun") != std::string_view::npos) {
                    fp.memWrites.addWild("active_");
                    fp.memWrites.addWild("grh_incoming_");
                }
            }
            continue;
        }

        // 2. `std::copy(srcBegin, srcEnd, dst.begin());`
        if (ln.starts_with("std::copy(") && ln.ends_with(");")) {
            const auto lastComma = ln.rfind(',');
            if (lastComma != std::string_view::npos) {
                const auto srcPart = ln.substr(10, lastComma - 10);
                auto dstPart = trimSv(ln.substr(lastComma + 1, ln.size() - lastComma - 3));
                collectExprReads(srcPart, fp.localReads, fp.accumHardOps, fp.memReads);
                if (dstPart.ends_with(".begin()")) {
                    dstPart.remove_suffix(8);
                    dstPart = trimSv(dstPart);
                }
                if (isValidIdentSv(dstPart) && isFunctionLocalPrefix(dstPart)) {
                    fp.localWrites.emplace(dstPart);
                    if (srcPart.find(std::string(dstPart) + ".size()") != std::string_view::npos) {
                        const std::string needle = std::string(dstPart);
                        std::size_t pos = 0, otherHits = 0;
                        while ((pos = srcPart.find(needle, pos)) != std::string_view::npos) {
                            const bool leftOk = (pos == 0 || !isIdentChar(srcPart[pos - 1]));
                            const bool rightOk = (pos + needle.size() == srcPart.size() || !isIdentChar(srcPart[pos + needle.size()]));
                            if (leftOk && rightOk) {
                                const auto after = srcPart.substr(pos + needle.size());
                                if (!after.starts_with(".size()")) ++otherHits;
                            }
                            pos += needle.size();
                        }
                        if (otherHits == 0) fp.localReads.erase(needle);
                    }
                } else {
                    addMemRefToFootprint(dstPart, fp.memWrites);
                    allLinesUnderstoodForPurity = false;
                }
                continue;
            }
        }

        // 3. `memcpy` / `__builtin_memcpy` (guaranteed single clause by `splitAtomicClauses`,
        //    AND still conservatively scan prefix before `memcpy(` just in case!)
        if (ln.find("memcpy(") != std::string_view::npos) {
            const auto mp = ln.find("memcpy(");
            if (mp > 0) {
                collectExprReads(ln.substr(0, mp), fp.localReads, fp.accumHardOps, fp.memReads);
            }
            const auto comma1 = ln.find(',', mp + 7);
            if (comma1 != std::string_view::npos) {
                auto dstArg = trimSv(ln.substr(mp + 7, comma1 - (mp + 7)));
                const auto rest = ln.substr(comma1 + 1);
                collectExprReads(rest, fp.localReads, fp.accumHardOps, fp.memReads);
                if (dstArg.starts_with("&")) dstArg.remove_prefix(1);
                dstArg = trimSv(dstArg);
                if (dstArg.ends_with(".data()")) dstArg.remove_suffix(7);
                std::size_t idEnd = 0;
                while (idEnd < dstArg.size() && isIdentChar(dstArg[idEnd])) ++idEnd;
                const auto dstBase = dstArg.substr(0, idEnd);
                if (isFunctionLocalPrefix(dstBase)) {
                    fp.localWrites.emplace(dstBase);
                } else if (isMemoryPrefix(dstBase)) {
                    fp.memWrites.addWild(std::string(dstBase));
                    allLinesUnderstoodForPurity = false;
                } else if (isAccumMaskPrefix(dstBase)) {
                    fp.accumHardOps.emplace(dstBase);
                    allLinesUnderstoodForPurity = false;
                } else {
                    if (!isOuterBlock) allLinesUnderstoodForPurity = false;
                }
                continue;
            }
        }

        // 4. `grh_progsynth_*` kernel calls
        if (ln.find("grh_progsynth_") != std::string_view::npos) {
            collectExprReads(ln, fp.localReads, fp.accumHardOps, fp.memReads);
            const bool isPureAsmHelper =
                isOuterBlock &&
                (ln.find("grh_progsynth_pack_bits_u8(") != std::string_view::npos ||
                 ln.find("grh_progsynth_rev_copy_u8(") != std::string_view::npos ||
                 ln.find("grh_progsynth_copy_n(") != std::string_view::npos) &&
                ln.find("grh_c_assembly_") != std::string_view::npos;
            if (!isPureAsmHelper) {
                allLinesUnderstoodForPurity = false;
                fp.hasOpaqueEffect = true;
                for (const auto& e : fp.memReads.exact) fp.memWrites.addWild(std::string(MemFootprint::baseOf(e)));
                for (const auto& w : fp.memReads.wild) fp.memWrites.addWild(w);
                for (const auto& v : fp.localReads) fp.localWrites.insert(v);
            }
            continue;
        }

        // 5. `auto& cell = <target>;`
        if (ln.starts_with("auto& ") && ln.ends_with(";")) {
            if (const auto asgn = splitLineAssign(ln)) {
                auto aliasName = trimSv(asgn->lhs.substr(6));
                if (isValidIdentSv(aliasName)) {
                    refAliases[std::string(aliasName)] = std::string(asgn->rhs);
                    collectExprReads(asgn->rhs, fp.localReads, fp.accumHardOps, fp.memReads);
                    continue;
                }
            }
        }

        // 6. Control-flow headers (`if (...)`, `if constexpr (...)`, `for (...)`)
        if (ln.starts_with("if ") || ln.starts_with("if(") ||
            ln.starts_with("for ") || ln.starts_with("for(")) {
            collectExprReads(ln, fp.localReads, fp.accumHardOps, fp.memReads);
            if (!checkPureCallSafety(ln)) {
                allLinesUnderstoodForPurity = false;
                fp.hasOpaqueEffect = true;
            }
            continue;
        }

        // 7. Assignment or declaration-with-init
        if (const auto asgn = splitLineAssign(ln)) {
            if (!checkPureCallSafety(asgn->rhs)) {
                allLinesUnderstoodForPurity = false;
                fp.hasOpaqueEffect = true;
            }
            collectExprReads(asgn->rhs, fp.localReads, fp.accumHardOps, fp.memReads);

            auto lhs = asgn->lhs;
            const auto sp = lhs.rfind(' ');
            const bool isTypedDecl = (sp != std::string_view::npos) && isTypeDeclPrefix(lhs.substr(0, sp));
            if (isTypedDecl) {
                // Extract declared variable name (last token on LHS, stripping trailing `[N]` array dim).
                auto declVar = trimSv(lhs.substr(sp + 1));
                if (const auto lbD = declVar.find('['); lbD != std::string_view::npos) {
                    declVar = trimSv(declVar.substr(0, lbD));
                }
                if (!isOuterBlock) {
                    if (clauses.size() == 1 && isValidIdentSv(declVar)) {
                        if (isFunctionLocalPrefix(declVar)) {
                            fp.localWrites.emplace(declVar);
                            fp.isConstAutoDecl = true;
                        } else if (isAccumMaskPrefix(declVar)) {
                            fp.accumHardOps.emplace(declVar);
                            allLinesUnderstoodForPurity = false;
                        } else {
                            // Untracked non-`grh_*` depth-0 declaration -> mark opaque so nothing moves across it!
                            allLinesUnderstoodForPurity = false;
                            fp.hasOpaqueEffect = true;
                        }
                    } else {
                        // Multi-clause depth-0 statement containing a function-scope declaration -> NEVER move!
                        if (isValidIdentSv(declVar) && isFunctionLocalPrefix(declVar)) {
                            fp.localWrites.emplace(declVar);
                        }
                        allLinesUnderstoodForPurity = false;
                        fp.hasOpaqueEffect = true;
                    }
                } else {
                    // Block-local decl inside `{ ... }` (e.g. `grh_c_assembly_*`, `grh_sh_*`, `next`, `sa`, `sw_s`).
                    // NEVER treat function-scoped `grh_l_*`/`grh_load_*`/`grh_condition_*` as block-local!
                    if (isValidIdentSv(declVar)) {
                        if (canBeBlockLocalVar(declVar)) {
                            blockDeclaredVars.emplace(declVar);
                        } else if (isFunctionLocalPrefix(declVar)) {
                            fp.localWrites.emplace(declVar);
                        }
                    }
                }
                continue;
            }

            // Plain LHS (no type keyword):
            if (const auto itA = refAliases.find(std::string(lhs)); itA != refAliases.end()) {
                addMemRefToFootprint(itA->second, fp.memWrites);
                allLinesUnderstoodForPurity = false;
                continue;
            }

            std::string_view lhsBase = lhs;
            const auto lb = lhs.find('[');
            if (lb != std::string_view::npos) {
                lhsBase = trimSv(lhs.substr(0, lb));
                collectExprReads(lhs.substr(lb), fp.localReads, fp.accumHardOps, fp.memReads);
            }

            if (isAccumMaskPrefix(lhsBase)) {
                allLinesUnderstoodForPurity = false;
                if (asgn->op == "|=" && lb == std::string_view::npos &&
                    asgn->rhs.find(lhsBase) == std::string_view::npos) {
                    fp.accumOrWrites.emplace(lhsBase);
                } else {
                    fp.accumHardOps.emplace(lhsBase);
                }
            } else if (isMemoryPrefix(lhsBase)) {
                allLinesUnderstoodForPurity = false;
                addMemRefToFootprint(lhs, fp.memWrites);
                if (asgn->op != "=") addMemRefToFootprint(lhs, fp.memReads);
            } else if (isFunctionLocalPrefix(lhsBase) && !blockDeclaredVars.contains(std::string(lhsBase))) {
                fp.localWrites.emplace(lhsBase);
                if (asgn->op != "=") fp.localReads.emplace(lhsBase);
            } else if (!blockDeclaredVars.contains(std::string(lhsBase))) {
                allLinesUnderstoodForPurity = false;
                fp.hasOpaqueEffect = true;
                fp.memWrites.allMem = true;
            }
            continue;
        }

        // Unrecognized non-assignment clause (e.g. `std::array<std::uint8_t, 152> grh_c_assembly_X{};` or `V16 v;`):
        if (isOuterBlock && ln.ends_with(";")) {
            auto noSemi = trimSv(ln.substr(0, ln.size() - 1));
            if (noSemi.ends_with("{}")) noSemi = trimSv(noSemi.substr(0, noSemi.size() - 2));
            if (const auto sp = noSemi.rfind(' ');
                sp != std::string_view::npos && isTypeDeclPrefix(noSemi.substr(0, sp))) {
                auto dv = trimSv(noSemi.substr(sp + 1));
                if (const auto lbD = dv.find('['); lbD != std::string_view::npos) dv = trimSv(dv.substr(0, lbD));
                if (isValidIdentSv(dv) && canBeBlockLocalVar(dv)) blockDeclaredVars.emplace(dv);
            }
        }
        std::unordered_set<std::string> unkLocals, unkAccum;
        MemFootprint unkMem;
        collectExprReads(ln, unkLocals, unkAccum, unkMem);
        for (const auto& v : unkLocals) fp.localReads.insert(v);
        for (const auto& a : unkAccum) fp.accumHardOps.insert(a);
        fp.memReads.mergeFrom(unkMem);
        if (!checkPureCallSafety(ln)) {
            allLinesUnderstoodForPurity = false;
            fp.hasOpaqueEffect = true;
            fp.memWrites.allMem = true;
            for (const auto& v : unkLocals) fp.localWrites.insert(v);
        } else if (!isOuterBlock) {
            allLinesUnderstoodForPurity = false;
        }
    }

    // Remove block-local declared variables from function-level read/write sets!
    for (const auto& bv : blockDeclaredVars) {
        fp.localReads.erase(bv);
        fp.localWrites.erase(bv);
    }

    // Defense-in-depth read sweep: guarantee NO function-scoped `grh_*` read anywhere in `st.code`
    // can EVER be missed by clause parsing (skipping only vars solely written by `st` itself!).
    {
        std::unordered_set<std::string> allLocals, allAccum;
        MemFootprint allMem;
        collectExprReads(st.code, allLocals, allAccum, allMem);
        for (const auto& v : allLocals) {
            if (!blockDeclaredVars.contains(v) && !fp.localWrites.contains(v)) {
                fp.localReads.insert(v);
            }
        }
    }

    // Determine `isPureLocalDef` and `savedCost`:
    if (allLinesUnderstoodForPurity && !fp.hasOpaqueEffect && fp.memWrites.empty() &&
        !fp.writesSyncOrByte && !fp.readsOrClearsSync &&
        fp.accumOrWrites.empty() && fp.accumHardOps.empty() &&
        !fp.localWrites.empty()) {
        bool selfRmw = false;
        for (const auto& w : fp.localWrites) {
            if (fp.localReads.contains(w)) { selfRmw = true; break; }
        }
        if (!selfRmw) {
            fp.isPureLocalDef = true;
            if (rawLines.size() == 1 && clauses.size() == 1) {
                if (const auto asgn = splitLineAssign(clauses[0])) {
                    fp.savedCost = estimateExprCost(asgn->rhs);
                } else {
                    fp.savedCost = 2;
                }
            } else {
                fp.savedCost = std::min<std::size_t>(120U, std::max<std::size_t>(4U, execLines * 2U));
            }
        }
    }

    return fp;
}

// =============================================================================
// ENGINE 1 (`GRHSIM_W16_GUARDED_MFFC`): Multi-Output & Aggregate Guarded Cone Specialization
// =============================================================================

// Check if `expr` is a valid pure predicate atom (`grh_l_*`, `grh_load_*`, `grh_storage_X[K]`, etc.).
inline bool isValidPredAtom(std::string_view sv) {
    sv = unwrapUintCastW16(sv);
    if (isValidIdentSv(sv)) {
        return isFunctionLocalPrefix(sv);
    }
    if (const auto ref = parseP13ArrayRef(sv, /*allowFrame=*/false, /*allow2D=*/true)) {
        return ref->prefix.starts_with("grh_storage_") ||
               ref->prefix.starts_with("grh_state_") ||
               ref->prefix.starts_with("grh_shadow_");
    }
    return false;
}

inline std::string canonicalPredAtom(std::string_view sv) {
    sv = unwrapUintCastW16(sv);
    if (const auto ref = parseP13ArrayRef(sv, /*allowFrame=*/false, /*allow2D=*/true)) {
        return ref->prefix + "[" + std::to_string(ref->index) + "]";
    }
    return std::string(sv);
}

// Parse top-level ternary `(<cond> ? <T> : <F>)`, handling `__builtin_unpredictable(...)`,
// outer `static_cast<UintTy>(...)`, and optional outer `& 0xMASK`.
struct ParsedTernary {
    std::string predAtom;
    bool condInverted = false; // true if cond is `!(P != 0)` or `(P == 0)`
    std::string_view trueArm;
    std::string_view falseArm;
};

inline std::optional<ParsedTernary> parseTopTernary(std::string_view expr) {
    expr = unwrapUintCastW16(expr);
    // Strip optional outer `((...) & <constMask>)`!
    {
        int par = 0;
        std::size_t topAmp = std::string_view::npos;
        for (std::size_t i = 0; i + 2 < expr.size(); ++i) {
            if (expr[i] == '(') ++par;
            else if (expr[i] == ')') --par;
            else if (par == 0 && expr.substr(i, 3) == " & ") {
                topAmp = i;
            }
        }
        if (topAmp != std::string_view::npos && parseUintLit(trimSv(expr.substr(topAmp + 3)))) {
            expr = unwrapUintCastW16(expr.substr(0, topAmp));
        }
    }

    // Find top-level ` ? ` and matching ` : `.
    int par = 0;
    std::size_t qPos = std::string_view::npos;
    std::size_t cPos = std::string_view::npos;
    int nestedQ = 0;
    for (std::size_t i = 0; i + 2 < expr.size(); ++i) {
        const char c = expr[i];
        if (c == '(') ++par;
        else if (c == ')') --par;
        else if (par == 0) {
            if (expr.substr(i, 3) == " ? ") {
                if (qPos == std::string_view::npos) qPos = i;
                else ++nestedQ;
                i += 2;
            } else if (expr.substr(i, 3) == " : ") {
                if (qPos != std::string_view::npos) {
                    if (nestedQ == 0) { cPos = i; break; }
                    --nestedQ;
                }
                i += 2;
            }
        }
    }
    if (qPos == std::string_view::npos || cPos == std::string_view::npos) return std::nullopt;

    auto cond = stripOuterParens(expr.substr(0, qPos));
    const auto tArm = stripOuterParens(expr.substr(qPos + 3, cPos - qPos - 3));
    const auto fArm = stripOuterParens(expr.substr(cPos + 3));

    if (cond.starts_with("__builtin_unpredictable(") && cond.ends_with(")")) {
        cond = stripOuterParens(cond.substr(24, cond.size() - 25));
    }
    bool inv = false;
    if (cond.starts_with("!")) {
        inv = true;
        cond = stripOuterParens(cond.substr(1));
    }
    if (cond.ends_with(" != 0")) {
        cond = stripOuterParens(cond.substr(0, cond.size() - 5));
    } else if (cond.ends_with(" != 0U")) {
        cond = stripOuterParens(cond.substr(0, cond.size() - 6));
    } else if (cond.ends_with(" != 0ULL")) {
        cond = stripOuterParens(cond.substr(0, cond.size() - 8));
    } else if (cond.ends_with(" == 0")) {
        inv = !inv;
        cond = stripOuterParens(cond.substr(0, cond.size() - 5));
    } else if (cond.ends_with(" == 0U")) {
        inv = !inv;
        cond = stripOuterParens(cond.substr(0, cond.size() - 6));
    } else if (cond.ends_with(" == 0ULL")) {
        inv = !inv;
        cond = stripOuterParens(cond.substr(0, cond.size() - 8));
    } else {
        return std::nullopt;
    }

    if (!isValidPredAtom(cond)) return std::nullopt;
    return ParsedTernary{canonicalPredAtom(cond), inv, tArm, fArm};
}

// Parse top-level zero-mask `bitAnd`: `(A & B)` or `((0 - static_cast<Ty>((P != 0))) & B)`.
// Returns 1 or 2 `(predAtom, otherOperand)` candidates!
struct ParsedBitAndCand {
    std::string predAtom;
    std::string_view coneExpr;
};

inline bool isNonTrappingBitAndCone(std::string_view sv) noexcept {
    // Mode 1B evaluates the root `gate & cone` unconditionally even when gated local defs are skipped
    // (staying zero-initialized), so never allow division/modulo/shift/indexing in `cone`.
    for (std::size_t i = 0; i < sv.size(); ++i) {
        const char c = sv[i];
        if (c == '/' || c == '%' || c == '[' || c == ']') return false;
        if (c == '<' && i + 1 < sv.size() && sv[i + 1] == '<') return false;
        if (c == '>' && i + 1 < sv.size() && sv[i + 1] == '>') return false;
        if (c == '-' && i + 1 < sv.size() && sv[i + 1] == '>') return false;
    }
    return true;
}

inline std::vector<ParsedBitAndCand> parseTopBitAnd(std::string_view expr) {
    std::vector<ParsedBitAndCand> out;
    expr = unwrapUintCastW16(expr);

    // Strip optional outer `((...) & <constMask>)`, verifying `&` is genuinely the root
    // operator (no lower-precedence `|`, `^`, `||`, `&&`, `?:`, `,` at paren depth 0).
    auto splitTopAmp = [](std::string_view s) -> std::optional<std::pair<std::string_view, std::string_view>> {
        int par = 0;
        std::size_t ampPos = std::string_view::npos;
        std::size_t count = 0;
        for (std::size_t i = 0; i < s.size(); ++i) {
            const char c = s[i];
            if (c == '(' || c == '[') ++par;
            else if (c == ')' || c == ']') {
                if (--par < 0) return std::nullopt;
            } else if (par == 0) {
                // Consume the scope operator in e.g. static_cast<std::uint32_t>.
                if (c == ':' && i + 1 < s.size() && s[i + 1] == ':') {
                    ++i;
                    continue;
                }
                if (c == '|' || c == '^' || c == '?' || c == ':' || c == ',')
                    return std::nullopt;
                if (c == '&') {
                    if (i + 1 < s.size() && s[i + 1] == '&') return std::nullopt;
                    if (i > 0 && i + 2 < s.size() && s[i - 1] == ' ' && s[i + 1] == ' ') {
                        ampPos = i - 1;
                        ++count;
                    } else {
                        return std::nullopt;
                    }
                }
            }
        }
        if (par != 0 || count != 1U || ampPos == std::string_view::npos) return std::nullopt;
        return std::make_pair(stripOuterParens(s.substr(0, ampPos)), stripOuterParens(s.substr(ampPos + 3)));
    };

    auto parts = splitTopAmp(expr);
    if (!parts) return out;
    if (parseUintLit(parts->second)) {
        // Unwrap `((A & B) & constMask)`!
        parts = splitTopAmp(unwrapUintCastW16(parts->first));
        if (!parts) return out;
    }

    auto extractBroadcastPred = [](std::string_view side) -> std::optional<std::string> {
        side = stripOuterParens(side);
        if (side.starts_with("0 - ")) {
            auto inner = unwrapUintCastW16(side.substr(4));
            if (inner.ends_with(" != 0")) {
                auto atom = stripOuterParens(inner.substr(0, inner.size() - 5));
                if (isValidPredAtom(atom)) return canonicalPredAtom(atom);
            }
        }
        return std::nullopt;
    };

    const auto lhs = parts->first;
    const auto rhs = parts->second;

    if (auto bp = extractBroadcastPred(lhs)) {
        out.push_back({std::move(*bp), rhs});
    } else if (isValidPredAtom(lhs) && !parseUintLit(rhs)) {
        out.push_back({canonicalPredAtom(lhs), rhs});
    }

    if (auto bp = extractBroadcastPred(rhs)) {
        if (out.empty() || out.front().predAtom != *bp) {
            out.push_back({std::move(*bp), lhs});
        }
    } else if (isValidPredAtom(rhs) && !parseUintLit(lhs)) {
        auto cp = canonicalPredAtom(rhs);
        if (out.empty() || out.front().predAtom != cp) {
            out.push_back({std::move(cp), lhs});
        }
    }

    return out;
}

enum class GatedRootKind {
    PublishMux,    // Kind 1: `{ [const] auto[&] next = ((P != 0) ? T : F); ... }`
    LocalMux,      // Kind 2: `grh_l_Y = ((P != 0) ? T : F);`
    PublishZero,   // Kind 3 (publish): `{ auto next = static_cast<UintTy>(P & T | (P!=0?T:0)); <zero-idempotent tail> }`
    LocalBitAnd,   // Kind 3 (local): `grh_l_Y = (P & T);`
    MaskedWrite    // Kind 4: `{ const bool grh_en = static_cast<bool>((P != 0)); auto& cell = ...; ... }`
};

struct GatedRoot {
    std::size_t stmtIdx = 0;
    GatedRootKind kind = GatedRootKind::LocalMux;
    std::string predAtom;
    bool invert = false;
    std::unordered_set<std::string> guardedVars;   // `grh_l_*` read ONLY in guarded arm / operand
    std::unordered_set<std::string> forbiddenVars; // `grh_l_*` read in fallback arm / pred / publish tail
    std::string pubDstRef;                         // scalar `grh_storage_*[idx]` for Mode 1A `PublishZero`
    std::size_t mode1ASkipCost = 0;                // extra cost saved if `PublishZero` root itself is skipped!
};

// Verify that a publish block (`{ auto next = ...; ... }`) is 100% zero-idempotent when `next == 0 && dst == 0`,
// and extract its scalar `dstRef` + `mode1ASkipCost` + any vars read in its tail.
inline bool parseZeroIdempotentPublishTail(const std::vector<std::string_view>& lines,
                                           std::string& outDstRef,
                                           std::size_t& outSkipCost,
                                           std::unordered_set<std::string>& outTailReads) {
    if (lines.size() < 4 || lines.front() != "{" || lines.back() != "}") return false;

    // Style A: `const std::uint8_t change_bit = static_cast<std::uint8_t>(next ^/<dst> or next != <dst>);`
    constexpr std::string_view kChgPfx = "const std::uint8_t change_bit = static_cast<std::uint8_t>(";
    if (lines[2].starts_with(kChgPfx) && lines[2].ends_with(");")) {
        auto cmpExpr = stripOuterParens(lines[2].substr(kChgPfx.size(), lines[2].size() - kChgPfx.size() - 2));
        std::string_view dstSv;
        if (cmpExpr.starts_with("next ^ ")) dstSv = trimSv(cmpExpr.substr(7));
        else if (cmpExpr.starts_with("next != ")) dstSv = trimSv(cmpExpr.substr(8));
        else return false;
        const auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/true);
        if (!dstRef || !dstRef->prefix.starts_with("grh_storage_")) return false;
        outDstRef = dstRef->prefix + "[" + std::to_string(dstRef->index) + "]";

        std::size_t cur = 3;
        // Handle already-Engine-2-guarded `if (__builtin_expect(change_bit != 0U, 0)) { ... }`!
        if (cur + 2 < lines.size() &&
            (lines[cur] == "if (__builtin_expect(change_bit != 0U, 0)) {" ||
             lines[cur] == "if (change_bit != 0U) {" || lines[cur] == "if (change_bit != 0) {") &&
            lines[lines.size() - 2] == "}") {
            // Check inner lines don't read any `grh_l_*` or write other non-storage.
            outSkipCost = 2U;
            return true;
        }

        if (cur < lines.size() - 1 && lines[cur].starts_with("const auto change_mask = -static_cast<") &&
            lines[cur].ends_with("(change_bit);")) {
            ++cur;
        }
        const std::string expectStore = std::string(dstSv) + " = next;";
        if (cur >= lines.size() - 1 || lines[cur] != expectStore) return false;
        ++cur;

        std::size_t orBytes = 0, masks = 0;
        for (std::size_t k = cur; k + 1 < lines.size(); ++k) {
            bool isOrByte = false;
            if (!isZeroIdempotentNotifyLine(lines[k], isOrByte)) return false;
            if (isOrByte) ++orBytes;
            else ++masks;
        }
        // Net savings per skipped publish root: compute(1) + store(1) + 2*orBytes + masks - check(1).
        outSkipCost = 1U + 2U * orBytes + masks;
        (void)outTailReads;
        return true;
    }

    // Style B: `if (next != <dst>) { ... }` (single `if` covering rest of block)
    if (lines[2].starts_with("if (next != ") && lines[2].ends_with(") {") &&
        lines[lines.size() - 2] == "}") {
        const auto dstSv = trimSv(lines[2].substr(12, lines[2].size() - 15));
        const auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/true);
        if (!dstRef || !dstRef->prefix.starts_with("grh_storage_")) return false;
        // Verify inner lines don't read any `grh_l_*` (only `next`, `dst`, `orByte`, `active_mask`, `chg`, `value_changed`).
        int depth = 1;
        for (std::size_t k = 3; k + 1 < lines.size(); ++k) {
            depth += stmtBraceDelta(lines[k]);
            if (k + 2 < lines.size() && depth <= 0) return false; // multiple top-level blocks!
            if (lines[k].find("grh_l_") != std::string_view::npos ||
                lines[k].find("grh_load_") != std::string_view::npos)
                return false;
        }
        if (depth != 0) return false;
        outDstRef = dstRef->prefix + "[" + std::to_string(dstRef->index) + "]";
        outSkipCost = 2U;
        return true;
    }

    // Style C: Direct `<dst> = next;` only
    if (lines.size() == 4 && lines[2].ends_with(" = next;")) {
        const auto dstSv = trimSv(lines[2].substr(0, lines[2].size() - 8));
        const auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/true);
        if (!dstRef || !dstRef->prefix.starts_with("grh_storage_")) return false;
        outDstRef = dstRef->prefix + "[" + std::to_string(dstRef->index) + "]";
        outSkipCost = 1U;
        return true;
    }

    // Style D: `<chgVar> |= static_cast<std::uint8_t>(next != <dst>);` followed by `<dst> = next;`
    if (lines.size() == 5 && lines[3].ends_with(" = next;")) {
        const auto dstSv = trimSv(lines[3].substr(0, lines[3].size() - 8));
        const auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/true);
        if (!dstRef || !dstRef->prefix.starts_with("grh_storage_")) return false;
        const std::string expectTail = " |= static_cast<std::uint8_t>(next != " + std::string(dstSv) + ");";
        if (!lines[2].ends_with(expectTail)) return false;
        const auto chgVar = trimSv(lines[2].substr(0, lines[2].size() - expectTail.size()));
        if (!isValidIdentSv(chgVar) || !isAccumMaskPrefix(chgVar)) return false;
        outDstRef = dstRef->prefix + "[" + std::to_string(dstRef->index) + "]";
        outSkipCost = 2U;
        return true;
    }

    return false;
}

inline void extractLocalVarsFromExpr(std::string_view sv, std::unordered_set<std::string>& out) {
    std::size_t p = 0;
    while (p < sv.size()) {
        const char c = sv[p];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            const std::size_t s = p++;
            while (p < sv.size() && isIdentChar(sv[p])) ++p;
            const auto tok = sv.substr(s, p - s);
            if (isFunctionLocalPrefix(tok)) out.emplace(tok);
        } else {
            ++p;
        }
    }
}

// Extract all candidate `GatedRoot`s from a balanced depth-0 statement `stmts[i]`.
inline void extractGatedRoots(std::size_t idx,
                              const emit::ModelStatement& st,
                              const StmtFootprint& fp,
                              std::vector<GatedRoot>& outRoots) {
    if (!fp.balanced || fp.isEmptyDecl || fp.hasOpaqueEffect) return;
    const auto lines = splitLinesTrimmed(st.code);
    if (lines.empty()) return;

    // 1. Single-line local assignment: `grh_l_Y = <rhs>;`
    if (lines.size() == 1 && fp.isPureLocalDef && !fp.isConstAutoDecl && fp.localWrites.size() == 1U) {
        const auto asgn = splitLineAssign(lines[0]);
        if (!asgn || asgn->op != "=") return;
        const auto rhs = asgn->rhs;

        // Kind 2: Local ternary
        if (rhs.find(" ? ") != std::string_view::npos) {
            if (auto tern = parseTopTernary(rhs)) {
                // Candidate for True arm (guarded when `cond` true -> invert = tern->condInverted)
                {
                    GatedRoot r;
                    r.stmtIdx = idx;
                    r.kind = GatedRootKind::LocalMux;
                    r.predAtom = tern->predAtom;
                    r.invert = tern->condInverted;
                    extractLocalVarsFromExpr(tern->trueArm, r.guardedVars);
                    extractLocalVarsFromExpr(tern->falseArm, r.forbiddenVars);
                    extractLocalVarsFromExpr(tern->predAtom, r.forbiddenVars);
                    for (const auto& fv : r.forbiddenVars) r.guardedVars.erase(fv);
                    if (!r.guardedVars.empty()) outRoots.push_back(std::move(r));
                }
                // Candidate for False arm (guarded when `cond` false -> invert = !tern->condInverted)
                {
                    GatedRoot r;
                    r.stmtIdx = idx;
                    r.kind = GatedRootKind::LocalMux;
                    r.predAtom = tern->predAtom;
                    r.invert = !tern->condInverted;
                    extractLocalVarsFromExpr(tern->falseArm, r.guardedVars);
                    extractLocalVarsFromExpr(tern->trueArm, r.forbiddenVars);
                    extractLocalVarsFromExpr(tern->predAtom, r.forbiddenVars);
                    for (const auto& fv : r.forbiddenVars) r.guardedVars.erase(fv);
                    if (!r.guardedVars.empty()) outRoots.push_back(std::move(r));
                }
                return;
            }
        }

        // Kind 3 (local): `grh_l_Y = P & cone;`
        if (rhs.find(" & ") != std::string_view::npos) {
            for (const auto& cand : parseTopBitAnd(rhs)) {
                if (!isNonTrappingBitAndCone(cand.coneExpr)) continue;
                GatedRoot r;
                r.stmtIdx = idx;
                r.kind = GatedRootKind::LocalBitAnd;
                r.predAtom = cand.predAtom;
                r.invert = false;
                extractLocalVarsFromExpr(cand.coneExpr, r.guardedVars);
                extractLocalVarsFromExpr(cand.predAtom, r.forbiddenVars);
                for (const auto& fv : r.forbiddenVars) r.guardedVars.erase(fv);
                if (!r.guardedVars.empty()) outRoots.push_back(std::move(r));
            }
        }
        return;
    }

    // 2. Multi-line `{ ... }` publish or masked-write block
    if (lines.size() >= 4 && lines.front() == "{" && lines.back() == "}") {
        const auto l1 = lines[1];

        // Kind 4: Masked state write `{ const bool grh_en = static_cast<bool>((<P> != 0)); auto& cell = ...; ... }`
        if (l1.starts_with("const bool grh_en = static_cast<bool>((") && l1.ends_with(" != 0));")) {
            const auto pSv = trimSv(l1.substr(39, l1.size() - 47));
            if (isValidPredAtom(pSv)) {
                // Verify `grh_val` is only used inside `grh_en ? grh_val : cell` and no other `grh_l_*` in cell/chg!
                std::unordered_set<std::string> gVars, fVars;
                extractLocalVarsFromExpr(pSv, fVars);
                bool sawSelect = false;
                bool ok = true;
                for (std::size_t k = 2; k + 1 < lines.size(); ++k) {
                    const auto ln = lines[k];
                    if (ln.starts_with("const auto grh_val = ")) {
                        extractLocalVarsFromExpr(ln.substr(21), gVars);
                    } else if (ln.find("grh_en") != std::string_view::npos &&
                               ln.find("? grh_val : cell") != std::string_view::npos) {
                        sawSelect = true;
                    } else if (ln.starts_with("auto& cell = ") || ln == "cell = next;" ||
                               ln.find(" |= static_cast<std::uint8_t>(next != cell);") != std::string_view::npos) {
                        extractLocalVarsFromExpr(ln, fVars);
                    } else {
                        ok = false;
                        break;
                    }
                }
                if (ok && sawSelect) {
                    for (const auto& fv : fVars) gVars.erase(fv);
                    if (!gVars.empty()) {
                        GatedRoot r;
                        r.stmtIdx = idx;
                        r.kind = GatedRootKind::MaskedWrite;
                        r.predAtom = canonicalPredAtom(pSv);
                        r.invert = false;
                        r.guardedVars = std::move(gVars);
                        r.forbiddenVars = std::move(fVars);
                        outRoots.push_back(std::move(r));
                    }
                }
            }
            return;
        }

        // Kind 1 / Kind 3 (Publish block): Line 1 is `[const ]auto[&] next = <rhs>;`
        std::string_view nextRhs;
        bool isScalarUintNext = false;
        if (l1.starts_with("const auto& next = ") && l1.ends_with(";")) {
            nextRhs = trimSv(l1.substr(19, l1.size() - 20));
        } else if (l1.starts_with("auto next = ") && l1.ends_with(";")) {
            nextRhs = trimSv(l1.substr(12, l1.size() - 13));
            if (nextRhs.starts_with("static_cast<std::uint")) isScalarUintNext = true;
        } else if (l1.starts_with("const auto next = ") && l1.ends_with(";")) {
            nextRhs = trimSv(l1.substr(18, l1.size() - 19));
            if (nextRhs.starts_with("static_cast<std::uint")) isScalarUintNext = true;
        } else {
            return;
        }

        // Collect any local vars referenced in lines[2 .. n-2] (all forbidden from being MFFC-only!).
        std::unordered_set<std::string> tailLocals;
        for (std::size_t k = 2; k + 1 < lines.size(); ++k) {
            extractLocalVarsFromExpr(lines[k], tailLocals);
        }

        // Check ternary publish mux (Kind 1, and ALSO Kind 3 PublishZero if fallback is literal 0!).
        if (nextRhs.find(" ? ") != std::string_view::npos) {
            if (auto tern = parseTopTernary(nextRhs)) {
                auto addTernCand = [&](std::string_view gArm, std::string_view fArm, bool inv) {
                    GatedRoot r;
                    r.stmtIdx = idx;
                    r.predAtom = tern->predAtom;
                    r.invert = inv;
                    extractLocalVarsFromExpr(gArm, r.guardedVars);
                    r.forbiddenVars = tailLocals;
                    extractLocalVarsFromExpr(fArm, r.forbiddenVars);
                    extractLocalVarsFromExpr(tern->predAtom, r.forbiddenVars);
                    for (const auto& fv : r.forbiddenVars) r.guardedVars.erase(fv);

                    // Check if fallback is literal 0 AND tail is scalar zero-idempotent -> PublishZero!
                    const auto fbLit = parseUintLit(fArm);
                    std::string dstRef;
                    std::size_t skipCost = 0;
                    std::unordered_set<std::string> dummy;
                    if (!inv && isScalarUintNext && fbLit && *fbLit == 0ULL && tailLocals.empty() &&
                        parseZeroIdempotentPublishTail(lines, dstRef, skipCost, dummy)) {
                        r.kind = GatedRootKind::PublishZero;
                        r.pubDstRef = std::move(dstRef);
                        r.mode1ASkipCost = skipCost;
                        outRoots.push_back(std::move(r));
                    } else if (!r.guardedVars.empty()) {
                        r.kind = GatedRootKind::PublishMux;
                        outRoots.push_back(std::move(r));
                    }
                };
                addTernCand(tern->trueArm, tern->falseArm, tern->condInverted);
                addTernCand(tern->falseArm, tern->trueArm, !tern->condInverted);
                return;
            }
        }

        // Check `bitAnd` publish (Kind 3 PublishZero)!
        if (isScalarUintNext && nextRhs.find(" & ") != std::string_view::npos) {
            std::string dstRef;
            std::size_t skipCost = 0;
            std::unordered_set<std::string> dummy;
            const bool isZeroPub = tailLocals.empty() &&
                parseZeroIdempotentPublishTail(lines, dstRef, skipCost, dummy);
            for (const auto& cand : parseTopBitAnd(nextRhs)) {
                if (!isNonTrappingBitAndCone(cand.coneExpr)) continue;
                GatedRoot r;
                r.stmtIdx = idx;
                r.predAtom = cand.predAtom;
                r.invert = false;
                extractLocalVarsFromExpr(cand.coneExpr, r.guardedVars);
                r.forbiddenVars = tailLocals;
                extractLocalVarsFromExpr(cand.predAtom, r.forbiddenVars);
                for (const auto& fv : r.forbiddenVars) r.guardedVars.erase(fv);
                if (isZeroPub) {
                    r.kind = GatedRootKind::PublishZero;
                    r.pubDstRef = dstRef;
                    r.mode1ASkipCost = skipCost;
                    outRoots.push_back(std::move(r));
                } else if (!r.guardedVars.empty()) {
                    // Even if tail isn't zero-idempotent, Mode 1B can still guard the MFFC of `coneExpr`!
                    r.kind = GatedRootKind::PublishMux;
                    outRoots.push_back(std::move(r));
                }
            }
        }
    }
}

// Check if moving statement `s` across statements in `(lo, hi)` (strictly exclusive on both ends,
// or `[lo, hi)` when moving up) is 100% dependency-safe.
// Specifically:
// - `movingDown` (`s -> placeIdx`, `s < placeIdx`): inspect every `k` in `(s, placeIdx)` NOT in `movingSet`.
// - `movingUp` (`s -> placeIdx`, `s > placeIdx`): inspect every `k` in `[placeIdx, s)` NOT in `movingSet`.
inline bool canStatementMoveTo(std::size_t s,
                               std::size_t placeIdx,
                               const std::vector<StmtFootprint>& fps,
                               const std::unordered_set<std::size_t>& movingSet,
                               const std::unordered_map<std::string, std::size_t>& ssaDefStmt) {
    const auto& sf = fps[s];
    if (s == placeIdx) return true;

    if (s < placeIdx) {
        // Moving `s` DOWN past `k in (s, placeIdx) \ movingSet`:
        // - `k` must NOT read or write any local written by `s`
        // - `k` must NOT write any local read by `s`
        // - `k` must NOT write any memory read by `s`
        // - `k` must NOT read or write any memory written by `s` (unless both are commuting `orByte` on active/incoming)
        // - `k` must NOT do hard op on any `accumOrWrites` of `s`, nor read/write any `accumHardOps` of `s`
        for (std::size_t k = s + 1; k < placeIdx; ++k) {
            if (movingSet.contains(k)) continue;
            const auto& kf = fps[k];
            if (kf.isEmptyDecl) continue;
            if (kf.hasOpaqueEffect) return false;
            for (const auto& w : sf.localWrites) {
                if (kf.localReads.contains(w) || kf.localWrites.contains(w)) return false;
            }
            for (const auto& r : sf.localReads) {
                if (kf.localWrites.contains(r)) return false;
            }
            if (kf.memWrites.overlaps(sf.memReads)) return false;
            if (!sf.memWrites.empty()) {
                // `sf.memWrites` may include `grh_storage_*` and/or `active_`/`grh_incoming_` (for Mode 1A PublishZero).
                if (kf.memReads.overlaps(sf.memWrites)) return false;
                // Check non-sync memory writes vs `kf.memWrites`:
                if (kf.memWrites.overlaps(sf.memWrites)) {
                    // Only allow overlap if EVERY overlapping write is commuting `orByte` on `active_`/`grh_incoming_`!
                    if (kf.readsOrClearsSync || sf.readsOrClearsSync || !kf.writesSyncOrByte || !sf.writesSyncOrByte)
                        return false;
                    // Verify no non-sync exact/wild overlap:
                    auto hasNonSyncOverlap = [](const MemFootprint& a, const MemFootprint& b) -> bool {
                        if (a.allMem || b.allMem) return true;
                        auto isSyncBase = [](std::string_view base) {
                            return base == "active_" || base == "grh_incoming_";
                        };
                        for (const auto& e : a.exact) {
                            const auto base = MemFootprint::baseOf(e);
                            if (isSyncBase(base)) continue;
                            if (b.exact.contains(e) || b.wild.contains(std::string(base))) return true;
                        }
                        for (const auto& w : a.wild) {
                            if (isSyncBase(w)) continue;
                            if (b.wild.contains(w)) return true;
                            for (const auto& e : b.exact) {
                                if (MemFootprint::baseOf(e) == w) return true;
                            }
                        }
                        return false;
                    };
                    if (hasNonSyncOverlap(sf.memWrites, kf.memWrites)) return false;
                }
            }
            for (const auto& a : sf.accumOrWrites) {
                if (kf.accumHardOps.contains(a)) return false;
            }
            for (const auto& a : sf.accumHardOps) {
                if (kf.accumOrWrites.contains(a) || kf.accumHardOps.contains(a)) return false;
            }
        }
        return true;
    }

    // Moving `s` UP past `k in [placeIdx, s) \ movingSet`:
    // First: every local read by `s` whose SSA def is NOT in `movingSet` must be defined `< placeIdx`!
    for (const auto& r : sf.localReads) {
        const auto itD = ssaDefStmt.find(r);
        if (itD != ssaDefStmt.end()) {
            if (!movingSet.contains(itD->second) && itD->second >= placeIdx) return false;
        }
    }
    for (std::size_t k = placeIdx; k < s; ++k) {
        if (movingSet.contains(k)) continue;
        const auto& kf = fps[k];
        if (kf.isEmptyDecl) continue;
        if (kf.hasOpaqueEffect) return false;
        for (const auto& w : sf.localWrites) {
            if (kf.localReads.contains(w) || kf.localWrites.contains(w)) return false;
        }
        for (const auto& r : sf.localReads) {
            if (kf.localWrites.contains(r)) return false;
        }
        if (kf.memWrites.overlaps(sf.memReads)) return false;
        if (!sf.memWrites.empty()) {
            if (kf.memReads.overlaps(sf.memWrites)) return false;
            if (kf.memWrites.overlaps(sf.memWrites)) {
                if (kf.readsOrClearsSync || sf.readsOrClearsSync || !kf.writesSyncOrByte || !sf.writesSyncOrByte)
                    return false;
                auto isSyncBase = [](std::string_view base) {
                    return base == "active_" || base == "grh_incoming_";
                };
                if (sf.memWrites.allMem || kf.memWrites.allMem) return false;
                for (const auto& e : sf.memWrites.exact) {
                    const auto base = MemFootprint::baseOf(e);
                    if (isSyncBase(base)) continue;
                    if (kf.memWrites.exact.contains(e) || kf.memWrites.wild.contains(std::string(base)))
                        return false;
                }
                for (const auto& w : sf.memWrites.wild) {
                    if (isSyncBase(w)) continue;
                    if (kf.memWrites.wild.contains(w)) return false;
                    for (const auto& e : kf.memWrites.exact) {
                        if (MemFootprint::baseOf(e) == w) return false;
                    }
                }
            }
        }
        for (const auto& a : sf.accumOrWrites) {
            if (kf.accumHardOps.contains(a)) return false;
        }
        for (const auto& a : sf.accumHardOps) {
            if (kf.accumOrWrites.contains(a) || kf.accumHardOps.contains(a)) return false;
        }
    }
    return true;
}

inline bool runMultiOutputGuardedConePass(std::vector<emit::ModelStatement>& stmts,
                                          ArrayLoopOptStats& stats,
                                          std::size_t& uid) {
    if (stmts.size() < 8) return false;

    constexpr std::size_t minCost = 32U;
    constexpr std::size_t maxRoots = 64U;

    // Cache-line-aware bonus: count distinct 64-element array buckets `(arrayBase, idx / 64)` read by a set of stmts.
    // Prevents inflating cost on contiguous 1-cache-line byte reductions while accurately rewarding scattered loads!
    auto cacheLineLoadBonus = [&](const auto& stmtIndices, const std::vector<StmtFootprint>& allFps) -> std::size_t {
        std::unordered_set<std::string> buckets;
        for (const auto s : stmtIndices) {
            for (const auto& e : allFps[s].memReads.exact) {
                const auto lb = e.find('[');
                const auto rb = e.find(']', lb == std::string::npos ? 0 : lb + 1);
                if (lb != std::string::npos && rb != std::string::npos) {
                    if (const auto idx = parseUintLit(std::string_view(e).substr(lb + 1, rb - lb - 1))) {
                        buckets.insert(e.substr(0, lb) + "#" + std::to_string(*idx / 64ULL));
                        continue;
                    }
                }
                buckets.insert(e);
            }
            for (const auto& w : allFps[s].memReads.wild) buckets.insert(w + "#*");
        }
        return buckets.size() * 3U;
    };

    const auto depths = computeBraceDepths(stmts);
    const std::size_t N = stmts.size();

    // 1. Analyze every depth-0 statement, collect empty decl positions & strict SSA def map!
    std::vector<StmtFootprint> fps(N);
    std::unordered_map<std::string, std::size_t> declaredAtStmt;
    std::unordered_map<std::string, std::size_t> defCount;
    std::unordered_map<std::string, std::size_t> ssaDefStmt;
    std::unordered_map<std::string, std::vector<std::size_t>> varUsers;

    for (std::size_t i = 0; i < N; ++i) {
        fps[i] = analyzeStatement(stmts[i], depths[i]);
        if (fps[i].isEmptyDecl) {
            std::vector<std::string> dv;
            if (parseEmptyDeclStmt(stmts[i].code, dv)) {
                for (auto& v : dv) declaredAtStmt.try_emplace(std::move(v), i);
            }
            continue;
        }
        for (const auto& mv : fps[i].mixedTopDecls) {
            declaredAtStmt.try_emplace(mv, i);
        }
        if (!fps[i].balanced) {
            // Unbalanced statement (inside an existing multi-stmt `if` / loop): record ALL local reads/writes
            // conservatively so we NEVER steal a variable used inside an unbalanced block!
            std::unordered_set<std::string> anyLocals, anyAccum;
            MemFootprint anyMem;
            collectExprReads(stmts[i].code, anyLocals, anyAccum, anyMem);
            for (const auto& v : anyLocals) {
                varUsers[v].push_back(i);
                ++defCount[v]; // conservatively prevent SSA movement of any var touched in unbalanced stmt!
            }
            fps[i].hasOpaqueEffect = true;
            fps[i].memWrites.allMem = true;
            fps[i].memReads.allMem = true;
            continue;
        }
        for (const auto& w : fps[i].localWrites) {
            ++defCount[w];
            ssaDefStmt[w] = i;
        }
        for (const auto& r : fps[i].localReads) {
            varUsers[r].push_back(i);
        }
    }

    // 2. Extract all candidate `GatedRoot`s across all depth-0 statements.
    std::vector<GatedRoot> allRoots;
    for (std::size_t i = 0; i < N; ++i) {
        extractGatedRoots(i, stmts[i], fps[i], allRoots);
    }
    if (allRoots.empty()) return false;

    // 3. Group candidate roots by `(predAtom, invert)` and split into intervals whenever `predAtom` is written!
    struct PredKey {
        std::string predAtom;
        bool invert = false;
        bool operator<(const PredKey& o) const {
            if (predAtom != o.predAtom) return predAtom < o.predAtom;
            return invert < o.invert;
        }
    };
    std::map<PredKey, std::vector<const GatedRoot*>> byPred;
    for (const auto& r : allRoots) {
        byPred[PredKey{r.predAtom, r.invert}].push_back(&r);
    }

    // Helper: check if statement `k` writes `predAtom`.
    auto stmtWritesPred = [&](std::size_t k, const std::string& predAtom) -> bool {
        const auto& kf = fps[k];
        if (kf.isEmptyDecl) return false;
        if (kf.hasOpaqueEffect) return true;
        if (isFunctionLocalPrefix(predAtom)) {
            return kf.localWrites.contains(predAtom);
        }
        MemFootprint pf;
        addMemRefToFootprint(predAtom, pf);
        return kf.memWrites.overlaps(pf);
    };

    // Candidate plan produced for one `(predAtom, invert)` interval.
    struct GuardPlan {
        std::string predAtom;
        bool invert = false;
        bool isMode1A = false; // true: `if ((P!=0) || (dst_or!=0)) { M U R_pub }`; false: `if ((P!=0/==0)) { M }`
        std::size_t placeIdx = 0;
        std::vector<std::size_t> movedStmts; // sorted original indices placed inside the `if`
        std::vector<std::size_t> outsideRoots; // root indices kept outside (Mode 1B)
        std::vector<std::string> pubDsts; // scalar `dst` list for Mode 1A `dst_or`
        std::size_t numOutputs = 0;
        std::size_t numMffcStmts = 0;
        std::size_t savedCost = 0;
    };

    auto buildMode1BPlan = [&](const std::string& predAtom, bool invert,
                               const std::vector<const GatedRoot*>& ivRoots) -> std::optional<GuardPlan> {
        if (ivRoots.empty()) return std::nullopt;
        // Deduplicate by `stmtIdx` (prefer side-effect root over local root if same stmt).
        std::unordered_map<std::size_t, const GatedRoot*> rootByStmt;
        for (const auto* r : ivRoots) {
            if (!rootByStmt.contains(r->stmtIdx)) rootByStmt[r->stmtIdx] = r;
        }

        // Determine `predDefIdx`: `predAtom` MUST be defined strictly before `placeIdx`!
        std::size_t predDefIdx = 0;
        bool predIsLocal = isFunctionLocalPrefix(predAtom);
        if (predIsLocal) {
            const auto itP = ssaDefStmt.find(predAtom);
            if (itP == ssaDefStmt.end() || defCount[predAtom] != 1U) return std::nullopt;
            predDefIdx = itP->second;
        }

        // All roots must appear strictly after `predDefIdx` (if local pred).
        std::unordered_set<std::size_t> rootStmtSet;
        std::unordered_set<std::string> forbiddenAll;
        if (predIsLocal) forbiddenAll.insert(predAtom);
        std::vector<std::string> worklist;
        std::size_t earliestRoot = N;

        for (const auto& [si, r] : rootByStmt) {
            if (predIsLocal && si <= predDefIdx) continue;
            rootStmtSet.insert(si);
            if (si < earliestRoot) earliestRoot = si;
            for (const auto& fv : r->forbiddenVars) forbiddenAll.insert(fv);
            for (const auto& gv : r->guardedVars) worklist.push_back(gv);
        }
        if (rootStmtSet.empty() || worklist.empty()) return std::nullopt;

        // Backward BFS through `PureLocalDef` statements with strict SSA `defCount == 1`.
        std::unordered_set<std::size_t> mffcSet;
        std::unordered_set<std::string> visitedVars;
        while (!worklist.empty()) {
            const std::string v = std::move(worklist.back());
            worklist.pop_back();
            if (!visitedVars.insert(v).second) continue;
            if (forbiddenAll.contains(v)) continue;
            const auto itCnt = defCount.find(v);
            if (itCnt == defCount.end() || itCnt->second != 1U) continue;
            const auto itDef = ssaDefStmt.find(v);
            if (itDef == ssaDefStmt.end()) continue;
            const std::size_t dIdx = itDef->second;
            if (predIsLocal && dIdx == predDefIdx) continue;
            if (!fps[dIdx].isPureLocalDef) continue;
            // Disallow a `PureLocalDef` that writes any forbidden var!
            bool writesForb = false;
            for (const auto& w : fps[dIdx].localWrites) {
                if (forbiddenAll.contains(w) || defCount[w] != 1U) { writesForb = true; break; }
            }
            if (writesForb) continue;
            if (mffcSet.insert(dIdx).second) {
                for (const auto& rVar : fps[dIdx].localReads) {
                    worklist.push_back(rVar);
                }
            }
        }
        if (mffcSet.empty()) return std::nullopt;

        // Subsumption: any local root (`LocalMux` / `LocalBitAnd`) that IS inside `mffcSet`
        // moves INSIDE the `if` (not left as an outside root)!
        // Any remaining outside roots define the placement point `placeIdx` = min outside root
        // that actually consumes a variable in `mffcSet`!
        std::unordered_set<std::size_t> outsideRootSet;
        for (const auto si : rootStmtSet) {
            if (!mffcSet.contains(si)) outsideRootSet.insert(si);
        }
        if (outsideRootSet.empty()) return std::nullopt;

        // Fixed-point pruning until EVERY invariant holds simultaneously!
        std::size_t placeIdx = N;
        for (;;) {
            // Recompute `placeIdx` = earliest outside root referencing any var defined in `mffcSet`.
            placeIdx = N;
            std::unordered_set<std::string> mffcDefs;
            for (const auto s : mffcSet) {
                for (const auto& w : fps[s].localWrites) mffcDefs.insert(w);
            }
            for (const auto rIdx : outsideRootSet) {
                const auto* r = rootByStmt[rIdx];
                for (const auto& gv : r->guardedVars) {
                    if (mffcDefs.contains(gv)) {
                        if (rIdx < placeIdx) placeIdx = rIdx;
                        break;
                    }
                }
            }
            if (placeIdx >= N || (predIsLocal && placeIdx <= predDefIdx)) return std::nullopt;

            std::vector<std::size_t> toRemove;
            for (const auto s : mffcSet) {
                bool keep = true;
                // 1. Every written var `w` of `s`:
                //    - must have ZERO uses outside `mffcSet U outsideRootSet`
                //    - must NEVER be used in `forbiddenVars` of any outside root
                //    - if declared via a separate empty decl (`declaredAtStmt`), that decl MUST precede `placeIdx`
                //    - if used directly by an outside root, MUST be pre-declared before `placeIdx`!
                for (const auto& w : fps[s].localWrites) {
                    const auto itDecl = declaredAtStmt.find(w);
                    if (itDecl != declaredAtStmt.end() && itDecl->second >= placeIdx) {
                        keep = false;
                        break;
                    }
                    const auto itU = varUsers.find(w);
                    if (itU == varUsers.end()) continue;
                    bool usedByOutsideRoot = false;
                    for (const auto uIdx : itU->second) {
                        if (mffcSet.contains(uIdx)) continue;
                        if (outsideRootSet.contains(uIdx)) {
                            const auto* r = rootByStmt[uIdx];
                            if (r->forbiddenVars.contains(w) || !r->guardedVars.contains(w)) {
                                keep = false;
                                break;
                            }
                            usedByOutsideRoot = true;
                        } else {
                            keep = false;
                            break;
                        }
                    }
                    if (!keep) break;
                    if (usedByOutsideRoot && (itDecl == declaredAtStmt.end() || itDecl->second >= placeIdx)) {
                        keep = false;
                        break;
                    }
                }
                if (keep) {
                    for (const auto& r : fps[s].localReads) {
                        const auto itDecl = declaredAtStmt.find(r);
                        if (itDecl != declaredAtStmt.end() && itDecl->second >= placeIdx) {
                            keep = false;
                            break;
                        }
                    }
                }
                // 2. Movement safety to `placeIdx`!
                if (keep && !canStatementMoveTo(s, placeIdx, fps, mffcSet, ssaDefStmt)) {
                    keep = false;
                }
                if (!keep) toRemove.push_back(s);
            }
            if (toRemove.empty()) break;
            for (const auto s : toRemove) mffcSet.erase(s);
            if (mffcSet.empty()) return std::nullopt;
        }

        // Compute `savedCost` (ALU cost + distinct 64-byte cache-line load bonus) and active outside roots.
        std::unordered_set<std::string> finalDefs;
        std::size_t totalCost = cacheLineLoadBonus(mffcSet, fps);
        for (const auto s : mffcSet) {
            totalCost += fps[s].savedCost;
            for (const auto& w : fps[s].localWrites) finalDefs.insert(w);
        }
        std::vector<std::size_t> activeRoots;
        for (const auto rIdx : outsideRootSet) {
            const auto* r = rootByStmt[rIdx];
            for (const auto& gv : r->guardedVars) {
                if (finalDefs.contains(gv)) {
                    activeRoots.push_back(rIdx);
                    break;
                }
            }
        }
        if (activeRoots.empty()) return std::nullopt;
        if (totalCost < minCost) return std::nullopt;

        GuardPlan plan;
        plan.predAtom = predAtom;
        plan.invert = invert;
        plan.isMode1A = false;
        plan.placeIdx = placeIdx;
        plan.movedStmts.assign(mffcSet.begin(), mffcSet.end());
        std::sort(plan.movedStmts.begin(), plan.movedStmts.end());
        std::sort(activeRoots.begin(), activeRoots.end());
        plan.outsideRoots = std::move(activeRoots);
        plan.numOutputs = plan.outsideRoots.size();
        plan.numMffcStmts = plan.movedStmts.size();
        plan.savedCost = totalCost;
        return plan;
    };

    auto buildMode1APlan = [&](const std::string& predAtom,
                               const std::vector<const GatedRoot*>& ivRoots) -> std::optional<GuardPlan> {
        // Collect all `PublishZero` roots (`invert == false`) in this interval!
        std::vector<const GatedRoot*> pubRoots;
        std::unordered_set<std::size_t> seenStmt;
        for (const auto* r : ivRoots) {
            if (r->kind == GatedRootKind::PublishZero && !r->invert && !r->pubDstRef.empty()) {
                if (seenStmt.insert(r->stmtIdx).second) pubRoots.push_back(r);
            }
        }
        if (pubRoots.empty()) return std::nullopt;
        std::sort(pubRoots.begin(), pubRoots.end(),
                  [](const GatedRoot* a, const GatedRoot* b) { return a->stmtIdx < b->stmtIdx; });
        if (pubRoots.size() > maxRoots) pubRoots.resize(maxRoots);

        std::size_t predDefIdx = 0;
        bool predIsLocal = isFunctionLocalPrefix(predAtom);
        if (predIsLocal) {
            const auto itP = ssaDefStmt.find(predAtom);
            if (itP == ssaDefStmt.end() || defCount[predAtom] != 1U) return std::nullopt;
            predDefIdx = itP->second;
        }
        // Filter out any root at/before `predDefIdx`.
        std::erase_if(pubRoots, [&](const GatedRoot* r) { return predIsLocal && r->stmtIdx <= predDefIdx; });
        if (pubRoots.empty()) return std::nullopt;

        // Place at `pubRoots.front()->stmtIdx` and greedily keep the maximal conflict-free subset of `pubRoots`
        // that can ALL legally move to `placeIdx`!
        const std::size_t placeIdx = pubRoots.front()->stmtIdx;
        std::unordered_set<std::size_t> chosenPubSet;
        std::vector<const GatedRoot*> chosenPubs;
        for (const auto* r : pubRoots) {
            chosenPubSet.insert(r->stmtIdx);
            chosenPubs.push_back(r);
        }

        // Backward BFS for pure MFFC feeding `chosenPubs`!
        std::unordered_set<std::size_t> movingSet = chosenPubSet;
        std::unordered_set<std::string> visitedVars;
        std::vector<std::string> worklist;
        for (const auto* r : chosenPubs) {
            for (const auto& gv : r->guardedVars) worklist.push_back(gv);
        }
        while (!worklist.empty()) {
            const std::string v = std::move(worklist.back());
            worklist.pop_back();
            if (!visitedVars.insert(v).second) continue;
            if (predIsLocal && v == predAtom) continue;
            const auto itCnt = defCount.find(v);
            if (itCnt == defCount.end() || itCnt->second != 1U) continue;
            const auto itDef = ssaDefStmt.find(v);
            if (itDef == ssaDefStmt.end()) continue;
            const std::size_t dIdx = itDef->second;
            if (predIsLocal && dIdx == predDefIdx) continue;
            if (!fps[dIdx].isPureLocalDef) continue;
            bool writesBad = false;
            for (const auto& w : fps[dIdx].localWrites) {
                if ((predIsLocal && w == predAtom) || defCount[w] != 1U) { writesBad = true; break; }
            }
            if (writesBad) continue;
            if (movingSet.insert(dIdx).second) {
                for (const auto& rv : fps[dIdx].localReads) worklist.push_back(rv);
            }
        }

        // Fixed-point prune ANY `s in movingSet` (whether publish root or MFFC node!) that fails
        // external-use check (for MFFC) or movement-to-`placeIdx` check!
        for (;;) {
            std::vector<std::size_t> toRemove;
            for (const auto s : movingSet) {
                bool keep = true;
                if (!chosenPubSet.contains(s)) {
                    // Pure MFFC node: every written var must have ZERO uses outside `movingSet`!
                    for (const auto& w : fps[s].localWrites) {
                        const auto itDecl = declaredAtStmt.find(w);
                        if (itDecl != declaredAtStmt.end() && itDecl->second >= placeIdx) {
                            keep = false;
                            break;
                        }
                        const auto itU = varUsers.find(w);
                        if (itU == varUsers.end()) continue;
                        for (const auto uIdx : itU->second) {
                            if (!movingSet.contains(uIdx)) { keep = false; break; }
                        }
                        if (!keep) break;
                    }
                } else {
                    for (const auto& w : fps[s].localWrites) {
                        const auto itDecl = declaredAtStmt.find(w);
                        if (itDecl != declaredAtStmt.end() && itDecl->second >= placeIdx) {
                            keep = false;
                            break;
                        }
                    }
                }
                if (keep) {
                    for (const auto& r : fps[s].localReads) {
                        const auto itDecl = declaredAtStmt.find(r);
                        if (itDecl != declaredAtStmt.end() && itDecl->second >= placeIdx) {
                            keep = false;
                            break;
                        }
                    }
                }
                if (keep && !canStatementMoveTo(s, placeIdx, fps, movingSet, ssaDefStmt)) {
                    keep = false;
                }
                if (!keep) toRemove.push_back(s);
            }
            if (toRemove.empty()) break;
            for (const auto s : toRemove) {
                movingSet.erase(s);
                chosenPubSet.erase(s);
            }
            if (chosenPubSet.empty()) return std::nullopt;
        }

        // Recompute `savedCost` and deduped `pubDsts`.
        std::size_t totalCost = 0;
        std::size_t mffcCount = 0;
        std::vector<std::string> pubDsts;
        std::unordered_set<std::string> dstSeen;
        std::unordered_map<std::size_t, const GatedRoot*> pubByIdx;
        for (const auto* r : chosenPubs) pubByIdx[r->stmtIdx] = r;

        std::vector<std::size_t> sortedMoved(movingSet.begin(), movingSet.end());
        std::sort(sortedMoved.begin(), sortedMoved.end());
        std::vector<std::size_t> mffcOnly;
        for (const auto s : sortedMoved) {
            if (chosenPubSet.contains(s)) {
                const auto* r = pubByIdx[s];
                totalCost += r->mode1ASkipCost;
                if (dstSeen.insert(r->pubDstRef).second) pubDsts.push_back(r->pubDstRef);
            } else {
                totalCost += fps[s].savedCost;
                mffcOnly.push_back(s);
                ++mffcCount;
            }
        }
        totalCost += cacheLineLoadBonus(mffcOnly, fps);
        if (pubDsts.empty()) return std::nullopt;
        // Require `savedCost >= minCost` (or `24` when >= 6 multi-output publishes!).
        const std::size_t effMinCost = (chosenPubSet.size() >= 6U && minCost > 24U) ? 24U : minCost;
        if (totalCost < effMinCost) return std::nullopt;

        GuardPlan plan;
        plan.predAtom = predAtom;
        plan.invert = false;
        plan.isMode1A = true;
        plan.placeIdx = placeIdx;
        plan.movedStmts = std::move(sortedMoved);
        plan.pubDsts = std::move(pubDsts);
        plan.numOutputs = chosenPubSet.size();
        plan.numMffcStmts = mffcCount;
        plan.savedCost = totalCost;
        return plan;
    };

    // 4. Evaluate every `(predAtom, invert)` interval and collect candidate `GuardPlan`s.
    std::vector<GuardPlan> candidates;
    for (const auto& [key, roots] : byPred) {
        std::vector<const GatedRoot*> sorted = roots;
        std::sort(sorted.begin(), sorted.end(),
                  [](const GatedRoot* a, const GatedRoot* b) { return a->stmtIdx < b->stmtIdx; });

        // Split `sorted` into maximal intervals with NO write to `key.predAtom` between consecutive roots.
        std::size_t pos = 0;
        while (pos < sorted.size()) {
            std::vector<const GatedRoot*> iv;
            iv.push_back(sorted[pos]);
            std::size_t prevIdx = sorted[pos]->stmtIdx;
            ++pos;
            while (pos < sorted.size()) {
                const std::size_t curIdx = sorted[pos]->stmtIdx;
                bool predModified = false;
                for (std::size_t k = prevIdx; k < curIdx; ++k) {
                    if (stmtWritesPred(k, key.predAtom)) { predModified = true; break; }
                }
                if (predModified) break;
                iv.push_back(sorted[pos]);
                prevIdx = curIdx;
                ++pos;
            }

            std::optional<GuardPlan> best;
            if (!key.invert) {
                best = buildMode1APlan(key.predAtom, iv);
            }
            if (auto p1b = buildMode1BPlan(key.predAtom, key.invert, iv)) {
                if (!best || p1b->savedCost > best->savedCost) {
                    best = std::move(p1b);
                }
            }
            if (best) candidates.push_back(std::move(*best));
        }
    }
    if (candidates.empty()) return false;

    // 5. Greedily select non-overlapping, mutually independent winning plans by DESCENDING `savedCost`!
    std::sort(candidates.begin(), candidates.end(), [](const GuardPlan& a, const GuardPlan& b) {
        if (a.savedCost != b.savedCost) return a.savedCost > b.savedCost;
        return a.placeIdx < b.placeIdx;
    });

    struct AcceptedMeta {
        GuardPlan plan;
        std::unordered_set<std::size_t> movedSet;
        std::unordered_set<std::size_t> rootSet;
        std::unordered_set<std::string> defs;
        std::unordered_set<std::string> reads;
        MemFootprint memReads;
        MemFootprint memWrites;
        std::size_t spanLo = 0;
        std::size_t spanHi = 0;
    };
    std::vector<AcceptedMeta> accepted;

    for (auto& cand : candidates) {
        AcceptedMeta m;
        m.spanLo = cand.placeIdx;
        m.spanHi = cand.placeIdx;
        for (const auto s : cand.movedStmts) {
            m.movedSet.insert(s);
            if (s < m.spanLo) m.spanLo = s;
            if (s > m.spanHi) m.spanHi = s;
            for (const auto& w : fps[s].localWrites) m.defs.insert(w);
            for (const auto& r : fps[s].localReads) m.reads.insert(r);
            m.memReads.mergeFrom(fps[s].memReads);
            m.memWrites.mergeFrom(fps[s].memWrites);
        }
        for (const auto r : cand.outsideRoots) {
            m.rootSet.insert(r);
            if (r < m.spanLo) m.spanLo = r;
            if (r > m.spanHi) m.spanHi = r;
        }
        if (isFunctionLocalPrefix(cand.predAtom)) {
            m.reads.insert(cand.predAtom);
        } else {
            addMemRefToFootprint(cand.predAtom, m.memReads);
        }

        bool conflict = false;
        for (const auto& ex : accepted) {
            // Check disjoint statement sets.
            for (const auto s : cand.movedStmts) {
                if (ex.movedSet.contains(s) || ex.rootSet.contains(s) || s == ex.plan.placeIdx) {
                    conflict = true; break;
                }
            }
            if (conflict) break;
            for (const auto r : cand.outsideRoots) {
                if (ex.movedSet.contains(r)) { conflict = true; break; }
            }
            if (conflict) break;
            if (ex.movedSet.contains(cand.placeIdx)) { conflict = true; break; }

            // Check no cross-dataflow between moved blocks (so simultaneous placement is 100% order-independent!).
            for (const auto& d : m.defs) {
                if (ex.reads.contains(d) || ex.defs.contains(d)) { conflict = true; break; }
            }
            if (conflict) break;
            for (const auto& d : ex.defs) {
                if (m.reads.contains(d)) { conflict = true; break; }
            }
            if (conflict) break;
            if (m.memWrites.overlaps(ex.memReads) || ex.memWrites.overlaps(m.memReads) ||
                m.memWrites.overlaps(ex.memWrites)) {
                conflict = true; break;
            }
        }
        if (conflict) continue;

        m.plan = std::move(cand);
        accepted.push_back(std::move(m));
    }
    if (accepted.empty()) return false;

    // 6. Rebuild `stmts` cleanly in ONE linear pass!
    std::unordered_set<std::size_t> allMoved;
    std::map<std::size_t, std::vector<const GuardPlan*>> plansAtPlace;
    for (const auto& acc : accepted) {
        for (const auto s : acc.plan.movedStmts) allMoved.insert(s);
        plansAtPlace[acc.plan.placeIdx].push_back(&acc.plan);
    }

    auto emitGuardStmt = [&](const GuardPlan& plan) -> emit::ModelStatement {
        std::string code;
        std::size_t approxBytes = 128;
        for (const auto s : plan.movedStmts) approxBytes += stmts[s].code.size() + 2;
        code.reserve(approxBytes);

        if (plan.isMode1A) {
            const std::size_t gid = uid++;
            code += "if ((";
            code += plan.predAtom;
            code += " != 0) || ((";
            for (std::size_t k = 0; k < plan.pubDsts.size(); ++k) {
                if (k > 0) code += " | ";
                code += "static_cast<std::uint64_t>(";
                code += plan.pubDsts[k];
                code += ")";
            }
            code += ") != 0ULL)) {\n";
            (void)gid;
        } else {
            code += "if (";
            code += plan.predAtom;
            code += plan.invert ? " == 0) {\n" : " != 0) {\n";
        }

        std::shared_ptr<const emit::CppOrigin> mergedOrigin;
        std::vector<core::OperationId> extraOps;
        for (const auto s : plan.movedStmts) {
            code += stmts[s].code;
            if (!code.empty() && code.back() != '\n') code.push_back('\n');
            if (stmts[s].origin) {
                if (!mergedOrigin) {
                    mergedOrigin = stmts[s].origin;
                } else {
                    if (stmts[s].origin->operation) extraOps.push_back(stmts[s].origin->operation);
                    extraOps.insert(extraOps.end(),
                                    stmts[s].origin->additionalOperations.begin(),
                                    stmts[s].origin->additionalOperations.end());
                }
            }
        }
        code += "}\n";

        if (mergedOrigin && !extraOps.empty()) {
            auto mOrig = std::make_shared<emit::CppOrigin>(*mergedOrigin);
            mOrig->additionalOperations.insert(mOrig->additionalOperations.end(),
                                               extraOps.begin(), extraOps.end());
            mergedOrigin = std::move(mOrig);
        }
        return emit::ModelStatement(std::move(code), std::move(mergedOrigin));
    };

    std::vector<emit::ModelStatement> rebuilt;
    rebuilt.reserve(stmts.size());
    for (std::size_t i = 0; i < N; ++i) {
        if (const auto itP = plansAtPlace.find(i); itP != plansAtPlace.end()) {
            for (const auto* p : itP->second) {
                rebuilt.push_back(emitGuardStmt(*p));
                ++stats.w16GuardedCones;
                if (p->isMode1A) ++stats.w16GuardedMode1A;
                else ++stats.w16GuardedMode1B;
                stats.w16GuardedOutputs += p->numOutputs;
                stats.w16GuardedMffcStmts += p->numMffcStmts;
            }
        }
        if (!allMoved.contains(i)) {
            rebuilt.push_back(std::move(stmts[i]));
        }
    }

    stmts = std::move(rebuilt);
    return true;
}

// =============================================================================
// ENGINE 3 (`GRHSIM_W16_SHANNON_FUSE`): Same-Predicate `grh_sh_out_` & `if` Fusion
//   Fuses `K >= 2` same-predicate `grh_sh_out_` Shannon blocks (e.g. `compute_node_85465`
//   8x 521-line blocks -> 1 `if`/`else` unlocking LLVM GVN/CSE + SLP!) AND fuses
//   consecutive same-predicate pure `if (<COND>) { ... }` blocks (with NO `else`).
// =============================================================================

struct ParsedShannonBlock {
    std::size_t stmtIdx = 0;
    std::string declLine; // `<Type> grh_sh_out_<ID>{};`
    std::string condExpr; // `<COND>` inside `if (<COND>) {`
    std::string thenBody;
    std::string elseBody;
    std::string postLines;
};

inline std::optional<ParsedShannonBlock> parseShannonBlock(std::size_t idx, const emit::ModelStatement& st) {
    if (st.code.find("grh_sh_out_") == std::string::npos) return std::nullopt;
    const auto lines = splitLinesTrimmed(st.code);
    if (lines.size() < 7 || lines.front() != "{" || lines.back() != "}") return std::nullopt;

    // Line 1: `<Type> grh_sh_out_<ID>{};`
    if (lines[1].find("grh_sh_out_") == std::string_view::npos || !lines[1].ends_with("{};"))
        return std::nullopt;

    // Line 2: `if (<COND>) {`
    if (!lines[2].starts_with("if (") || !lines[2].ends_with(") {")) return std::nullopt;
    const auto condSv = lines[2].substr(4, lines[2].size() - 7);
    if (!p8_detail::isPureSimpleExpr(condSv)) return std::nullopt;

    // Walk brace depth starting inside `if (<COND>) {` (depth = 1) to find `} else {` at depth 0 -> 1,
    // and matching closing `}` returning to depth 0!
    int depth = 1;
    std::size_t elseLine = SIZE_MAX;
    std::size_t endIfLine = SIZE_MAX;
    for (std::size_t k = 3; k + 1 < lines.size(); ++k) {
        if (depth == 1 && lines[k] == "} else {" && elseLine == SIZE_MAX) {
            elseLine = k;
            continue;
        }
        depth += stmtBraceDelta(lines[k]);
        if (depth == 0) {
            if (lines[k] != "}") return std::nullopt;
            endIfLine = k;
            break;
        }
        if (depth < 0) return std::nullopt;
    }
    if (elseLine == SIZE_MAX || endIfLine == SIZE_MAX) return std::nullopt;

    ParsedShannonBlock sb;
    sb.stmtIdx = idx;
    sb.declLine = std::string(lines[1]);
    sb.condExpr = std::string(condSv);
    for (std::size_t k = 3; k < elseLine; ++k) {
        sb.thenBody.append(lines[k]);
        sb.thenBody.push_back('\n');
    }
    for (std::size_t k = elseLine + 1; k < endIfLine; ++k) {
        sb.elseBody.append(lines[k]);
        sb.elseBody.push_back('\n');
    }
    for (std::size_t k = endIfLine + 1; k + 1 < lines.size(); ++k) {
        sb.postLines.append(lines[k]);
        sb.postLines.push_back('\n');
    }
    return sb;
}

struct ParsedPlainIfBlock {
    std::size_t stmtIdx = 0;
    std::string condExpr;
    std::string body;
};

inline std::optional<ParsedPlainIfBlock> parsePlainIfBlock(std::size_t idx, const emit::ModelStatement& st) {
    if (!st.code.starts_with("if (")) return std::nullopt;
    const auto openNl = st.code.find(") {\n");
    if (openNl == std::string::npos || openNl > 256) return std::nullopt;
    const auto condSv = std::string_view(st.code).substr(4, openNl - 4);
    if (!p8_detail::isPureSimpleExpr(condSv)) return std::nullopt;
    const std::size_t openBrace = openNl + 2;
    int depth = 1;
    bool inStr = false, inChr = false;
    std::size_t p = openBrace + 1;
    while (p < st.code.size() && depth > 0) {
        const char c = st.code[p];
        if (c == '\\' && (inStr || inChr) && p + 1 < st.code.size()) { p += 2; continue; }
        if (c == '"' && !inChr) inStr = !inStr;
        else if (c == '\'' && !inStr) inChr = !inChr;
        else if (!inStr && !inChr) {
            if (c == '{') ++depth;
            else if (c == '}') --depth;
        }
        ++p;
    }
    if (depth != 0) return std::nullopt;
    if (!trimSv(std::string_view(st.code).substr(p)).empty()) return std::nullopt; // has `else` or trailing code!
    ParsedPlainIfBlock ib;
    ib.stmtIdx = idx;
    ib.condExpr = std::string(condSv);
    ib.body = st.code.substr(openBrace + 1, (p - 1) - (openBrace + 1));
    return ib;
}

inline bool runSamePredIfFusionPass(std::vector<emit::ModelStatement>& stmts,
                                    ArrayLoopOptStats& stats) {
    if (stmts.size() < 2) return false;

    bool anyChanged = false;

    // Part A: Fuse same-predicate `grh_sh_out_` Shannon blocks (consecutive or hoisting across up to 64
    // non-conflicting statements, preserving 100% dependency & `<COND>` invariance!).
    {
        const auto depths = computeBraceDepths(stmts);
        const std::size_t N = stmts.size();
        std::vector<std::optional<ParsedShannonBlock>> shBlocks(N);
        std::size_t shCount = 0;
        for (std::size_t i = 0; i < N; ++i) {
            if (depths[i] == 0 && stmts[i].code.find("grh_sh_out_") != std::string::npos) {
                shBlocks[i] = parseShannonBlock(i, stmts[i]);
                if (shBlocks[i]) ++shCount;
            }
        }

        if (shCount >= 2U) {
            std::vector<StmtFootprint> fps(N);
            std::unordered_map<std::string, std::size_t> ssaDefStmt;
            for (std::size_t i = 0; i < N; ++i) {
                fps[i] = analyzeStatement(stmts[i], depths[i]);
                for (const auto& w : fps[i].localWrites) ssaDefStmt[w] = i;
            }

            std::vector<bool> consumed(N, false);
            bool shChanged = false;

            for (std::size_t i = 0; i < N; ++i) {
                if (consumed[i] || !shBlocks[i]) continue;
                const auto& first = *shBlocks[i];

                // Extract cond reads to verify `<COND>` is never overwritten by any fused or intervening stmt.
                std::unordered_set<std::string> condLocals, condAccum;
                MemFootprint condMem;
                collectExprReads(first.condExpr, condLocals, condAccum, condMem);

                auto modifiesCond = [&](const StmtFootprint& f) -> bool {
                    if (f.hasOpaqueEffect) return true;
                    for (const auto& v : condLocals) if (f.localWrites.contains(v)) return true;
                    for (const auto& a : condAccum) if (f.accumOrWrites.contains(a) || f.accumHardOps.contains(a)) return true;
                    return f.memWrites.overlaps(condMem);
                };
                if (modifiesCond(fps[i])) continue;

                std::vector<std::size_t> group = {i};
                std::unordered_set<std::size_t> groupSet = {i};
                std::unordered_set<std::string> groupWrites = fps[i].localWrites;
                MemFootprint groupMemWrites = fps[i].memWrites;

                const std::size_t maxLook = std::min<std::size_t>(N, i + 65U);
                for (std::size_t j = i + 1; j < maxLook; ++j) {
                    if (consumed[j]) continue;
                    if (modifiesCond(fps[j])) break; // `<COND>` changed -> stop scanning!
                    if (!shBlocks[j] || shBlocks[j]->condExpr != first.condExpr) continue;

                    // Check `j` does NOT depend on any earlier block in `group` (since `j`'s arm runs before
                    // earlier blocks' `postLines`!), AND can legally hoist to `i`!
                    bool depOnGroup = false;
                    for (const auto& r : fps[j].localReads) {
                        if (groupWrites.contains(r)) { depOnGroup = true; break; }
                    }
                    if (!depOnGroup && fps[j].memReads.overlaps(groupMemWrites)) depOnGroup = true;
                    if (!depOnGroup && fps[j].memWrites.overlaps(groupMemWrites)) depOnGroup = true;
                    if (depOnGroup) continue;

                    groupSet.insert(j);
                    if (!canStatementMoveTo(j, i, fps, groupSet, ssaDefStmt)) {
                        groupSet.erase(j);
                        continue;
                    }
                    group.push_back(j);
                    for (const auto& w : fps[j].localWrites) groupWrites.insert(w);
                    groupMemWrites.mergeFrom(fps[j].memWrites);
                }

                if (group.size() >= 2U) {
                    std::string fused;
                    std::size_t totalSz = 128;
                    for (const auto g : group) totalSz += stmts[g].code.size();
                    fused.reserve(totalSz);

                    fused += "{\n";
                    for (const auto g : group) {
                        fused += shBlocks[g]->declLine;
                        fused.push_back('\n');
                    }
                    fused += "if (";
                    fused += first.condExpr;
                    fused += ") {\n";
                    for (const auto g : group) {
                        fused += "{\n";
                        fused += shBlocks[g]->thenBody;
                        fused += "}\n";
                    }
                    fused += "} else {\n";
                    for (const auto g : group) {
                        fused += "{\n";
                        fused += shBlocks[g]->elseBody;
                        fused += "}\n";
                    }
                    fused += "}\n";
                    for (const auto g : group) {
                        fused += shBlocks[g]->postLines;
                    }
                    fused += "}\n";

                    // Merge origins across fused blocks.
                    std::shared_ptr<const emit::CppOrigin> baseOrig;
                    std::vector<core::OperationId> extraOps;
                    for (const auto g : group) {
                        const auto& org = stmts[g].origin;
                        if (!org) continue;
                        if (!baseOrig) baseOrig = org;
                        else {
                            if (org->operation) extraOps.push_back(org->operation);
                            extraOps.insert(extraOps.end(), org->additionalOperations.begin(),
                                            org->additionalOperations.end());
                        }
                    }
                    if (baseOrig && !extraOps.empty()) {
                        auto mOrig = std::make_shared<emit::CppOrigin>(*baseOrig);
                        mOrig->additionalOperations.insert(mOrig->additionalOperations.end(),
                                                           extraOps.begin(), extraOps.end());
                        baseOrig = std::move(mOrig);
                    }

                    stmts[i] = emit::ModelStatement(std::move(fused), std::move(baseOrig));
                    consumed[i] = true;
                    for (std::size_t k = 1; k < group.size(); ++k) {
                        const auto g = group[k];
                        stmts[g].code.clear();
                        stmts[g].origin.reset();
                        consumed[g] = true;
                    }
                    ++stats.w16ShannonFusions;
                    stats.w16ShannonBlocksFused += group.size();
                    shChanged = true;
                    anyChanged = true;
                }
            }

            if (shChanged) {
                std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
            }
        }
    }

    // Part B: Fuse consecutive plain `if (<COND>) { ... }` blocks (no `else`) sharing identical `<COND>`
    // whenever the first block does NOT modify any variable/memory in `<COND>`!
    {
        const auto depths = computeBraceDepths(stmts);
        const std::size_t N = stmts.size();
        bool ifChanged = false;
        std::size_t i = 0;
        while (i + 1 < N) {
            if (depths[i] != 0) { ++i; continue; }
            auto first = parsePlainIfBlock(i, stmts[i]);
            if (!first) { ++i; continue; }

            std::unordered_set<std::string> condLocals, condAccum;
            MemFootprint condMem;
            collectExprReads(first->condExpr, condLocals, condAccum, condMem);

            auto modifiesCond = [&](const StmtFootprint& f) -> bool {
                if (f.hasOpaqueEffect) return true;
                for (const auto& v : condLocals) if (f.localWrites.contains(v)) return true;
                for (const auto& a : condAccum) if (f.accumOrWrites.contains(a) || f.accumHardOps.contains(a)) return true;
                return f.memWrites.overlaps(condMem);
            };

            const auto fpFirst = analyzeStatement(stmts[i], depths[i]);
            if (modifiesCond(fpFirst)) { ++i; continue; }

            std::vector<ParsedPlainIfBlock> run;
            run.push_back(std::move(*first));
            std::size_t j = i + 1;
            while (j < N && depths[j] == 0) {
                auto nxt = parsePlainIfBlock(j, stmts[j]);
                if (!nxt || nxt->condExpr != run.front().condExpr) break;
                const auto fpNxt = analyzeStatement(stmts[j], depths[j]);
                run.push_back(std::move(*nxt));
                ++j;
                if (modifiesCond(fpNxt)) break; // can include `nxt` as last in run, but nothing after!
            }

            if (run.size() >= 2U) {
                std::string fused;
                std::size_t totalSz = 64;
                for (const auto& b : run) totalSz += b.body.size() + 8;
                fused.reserve(totalSz);
                fused += "if (";
                fused += run.front().condExpr;
                fused += ") {\n";
                for (const auto& b : run) {
                    fused += "{\n";
                    fused += b.body;
                    if (!fused.empty() && fused.back() != '\n') fused.push_back('\n');
                    fused += "}\n";
                }
                fused += "}\n";

                const std::size_t lastIdx = run.back().stmtIdx;
                auto merged = mergeStmtOrigins(stmts, i, lastIdx);
                stmts[i] = emit::ModelStatement(std::move(fused), std::move(merged));
                for (std::size_t k = i + 1; k <= lastIdx; ++k) {
                    stmts[k].code.clear();
                    stmts[k].origin.reset();
                }
                ++stats.w16IfFusions;
                stats.w16IfBlocksFused += run.size();
                ifChanged = true;
                anyChanged = true;
                i = lastIdx + 1;
            } else {
                ++i;
            }
        }
        if (ifChanged) {
            std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
        }
    }

    return anyChanged;
}

// Master Wave 16 Tier 1B-M2 orchestrator (default ON, `-gen-progsynth-w16-guarded-cone`).
inline bool runW16GuardedConePasses(std::vector<emit::ModelStatement>& stmts,
                                    ArrayLoopOptStats& stats,
                                    std::size_t& uid) {
    if (!core::generationFlag("progsynth-w16-guarded-cone", true)) return false;
    bool changed = false;
    if (runHighFanoutPublishGuardPass(stmts, stats)) changed = true;
    if (runMultiOutputGuardedConePass(stmts, stats, uid)) changed = true;
    if (runSamePredIfFusionPass(stmts, stats)) changed = true;
    return changed;
}

} // namespace wolvrix::lib::transform::progsynth::w16_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P16_WAVE_HPP
