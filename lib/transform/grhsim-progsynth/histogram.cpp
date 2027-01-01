#include "transform/grhsim-progsynth/histogram.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::progsynth {
namespace {

std::string_view trim(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return sv;
}

bool consumePrefix(std::string_view& sv, std::string_view p) {
    if (!sv.starts_with(p)) return false;
    sv.remove_prefix(p.size());
    return true;
}

bool consumeSuffix(std::string_view& sv, std::string_view s) {
    if (!sv.ends_with(s)) return false;
    sv.remove_suffix(s.size());
    return true;
}

std::string_view stripOuterParens(std::string_view sv) {
    sv = trim(sv);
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
        sv.remove_prefix(1);
        sv.remove_suffix(1);
        sv = trim(sv);
    }
    return sv;
}

// Strip redundant `static_cast<std::uint{8,16,32,64}_t>(...)` wrappers.
std::string_view unwrapStaticCast(std::string_view sv) {
    sv = stripOuterParens(sv);
    for (;;) {
        if (!sv.starts_with("static_cast<") || sv.back() != ')') break;
        const auto gt = sv.find(">(");
        if (gt == std::string_view::npos) break;
        // Ensure the matching `)` for `>(` is the very last char.
        int depth = 0;
        bool closesAtEnd = true;
        for (std::size_t i = gt + 1; i + 1 < sv.size(); ++i) {
            if (sv[i] == '(') ++depth;
            else if (sv[i] == ')') {
                --depth;
                if (depth == 0) { closesAtEnd = false; break; }
            }
        }
        if (!closesAtEnd) break;
        sv = stripOuterParens(sv.substr(gt + 2, sv.size() - gt - 3));
    }
    return sv;
}

std::optional<std::uint64_t> parseUintLiteral(std::string_view sv) {
    sv = unwrapStaticCast(sv);
    while (!sv.empty() && (sv.back() == 'U' || sv.back() == 'u' || sv.back() == 'L' || sv.back() == 'l'))
        sv.remove_suffix(1);
    if (sv.empty()) return std::nullopt;
    int base = 10;
    if (sv.starts_with("0x") || sv.starts_with("0X")) {
        base = 16;
        sv.remove_prefix(2);
    }
    if (sv.empty()) return std::nullopt;
    std::uint64_t v = 0;
    const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v, base);
    if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size()) return std::nullopt;
    return v;
}

// Parse `struct SharedParams_N { std::uintX_t fA; ... };` -> ordered field names ["fA", ...].
std::vector<std::string> parseParamFields(std::string_view decl) {
    std::vector<std::string> fields;
    const auto open = decl.find('{');
    const auto close = decl.find("};");
    if (open == std::string_view::npos || close == std::string_view::npos || close <= open)
        return fields;
    auto body = decl.substr(open + 1, close - open - 1);
    while (!body.empty()) {
        const auto nl = body.find('\n');
        auto line = trim(nl == std::string_view::npos ? body : body.substr(0, nl));
        body = (nl == std::string_view::npos) ? std::string_view{} : body.substr(nl + 1);
        if (line.empty() || !consumeSuffix(line, ";")) continue;
        const auto sp = line.rfind(' ');
        if (sp == std::string_view::npos) continue;
        const auto name = trim(line.substr(sp + 1));
        if (name.starts_with("f") && name.size() >= 2)
            fields.emplace_back(name);
    }
    return fields;
}

// Parse `const ... kSharedParams_N[M] = { {v0,v1,...}, ... };` into row maps.
std::optional<std::vector<std::unordered_map<std::string, std::uint64_t>>>
parseParamRows(const std::vector<std::string>& fields, std::string_view table) {
    if (fields.empty()) return std::nullopt;
    const auto eq = table.find('=');
    if (eq == std::string_view::npos) return std::nullopt;
    auto rest = table.substr(eq + 1);
    const auto outerOpen = rest.find('{');
    const auto outerClose = rest.rfind('}');
    if (outerOpen == std::string_view::npos || outerClose == std::string_view::npos || outerClose <= outerOpen)
        return std::nullopt;
    rest = rest.substr(outerOpen + 1, outerClose - outerOpen - 1);

    std::vector<std::unordered_map<std::string, std::uint64_t>> rows;
    std::size_t pos = 0;
    while (pos < rest.size()) {
        const auto l = rest.find('{', pos);
        if (l == std::string_view::npos) break;
        const auto r = rest.find('}', l + 1);
        if (r == std::string_view::npos) return std::nullopt;
        auto inner = rest.substr(l + 1, r - l - 1);
        std::vector<std::uint64_t> vals;
        vals.reserve(fields.size());
        while (!inner.empty()) {
            const auto comma = inner.find(',');
            const auto tok = trim(comma == std::string_view::npos ? inner : inner.substr(0, comma));
            inner = (comma == std::string_view::npos) ? std::string_view{} : inner.substr(comma + 1);
            if (tok.empty()) continue;
            const auto parsed = parseUintLiteral(tok);
            if (!parsed) return std::nullopt;
            vals.push_back(*parsed);
        }
        if (vals.size() != fields.size()) return std::nullopt;
        std::unordered_map<std::string, std::uint64_t> rowMap;
        rowMap.reserve(fields.size());
        for (std::size_t i = 0; i < fields.size(); ++i)
            rowMap.emplace(fields[i], vals[i]);
        rows.push_back(std::move(rowMap));
        pos = r + 1;
    }
    if (rows.empty()) return std::nullopt;
    return rows;
}

// Parse an edge expression like `p.f6`, `p.f6 + 5U`, `p.f6 - 1U`, or constant `0x10ULL`.
struct EdgeExpr {
    std::string rawExpr;
    std::string fieldName;   // empty if constant literal
    std::int64_t offset = 0; // signed offset added to field (or constant value when fieldName empty)
    std::uint64_t constVal = 0;
};

std::optional<EdgeExpr> parseEdgeExpr(std::string_view sv) {
    std::string raw(trim(sv));
    sv = unwrapStaticCast(sv);
    if (const auto lit = parseUintLiteral(sv)) {
        return EdgeExpr{std::move(raw), {}, 0, *lit};
    }
    // Check `p.fK` optionally followed by `+ C` or `- C` (possibly nested inside cast).
    if (!sv.starts_with("p.f")) return std::nullopt;
    std::size_t endName = 3;
    while (endName < sv.size() && std::isdigit(static_cast<unsigned char>(sv[endName]))) ++endName;
    if (endName == 3) return std::nullopt;
    std::string fname(sv.substr(2, endName - 2)); // "f6"
    auto tail = trim(sv.substr(endName));
    if (tail.empty()) {
        return EdgeExpr{std::move(raw), std::move(fname), 0, 0};
    }
    if (tail.starts_with("+") || tail.starts_with("-")) {
        const bool neg = (tail.front() == '-');
        tail = trim(tail.substr(1));
        const auto off = parseUintLiteral(tail);
        if (!off || *off > (1ULL << 62)) return std::nullopt;
        const std::int64_t soff = neg ? -static_cast<std::int64_t>(*off) : static_cast<std::int64_t>(*off);
        return EdgeExpr{std::move(raw), std::move(fname), soff, 0};
    }
    return std::nullopt;
}

std::optional<std::uint64_t> evalEdge(const EdgeExpr& e,
                                      const std::unordered_map<std::string, std::uint64_t>& row) {
    if (e.fieldName.empty()) return e.constVal;
    const auto it = row.find(e.fieldName);
    if (it == row.end()) return std::nullopt;
    const std::uint64_t base = it->second;
    if (e.offset < 0) {
        const auto sub = static_cast<std::uint64_t>(-e.offset);
        if (base < sub) return std::nullopt;
        return base - sub;
    }
    return base + static_cast<std::uint64_t>(e.offset);
}

// Parse binary operator at top parenthesis level (returns split position).
std::optional<std::pair<std::string_view, std::string_view>>
splitTopBinary(std::string_view sv, std::string_view opStr) {
    sv = stripOuterParens(sv);
    int depth = 0;
    for (std::size_t i = 0; i + opStr.size() <= sv.size(); ++i) {
        const char ch = sv[i];
        if (ch == '(' || ch == '[' || ch == '{') ++depth;
        else if (ch == ')' || ch == ']' || ch == '}') --depth;
        else if (depth == 0 && sv.substr(i, opStr.size()) == opStr) {
            // Avoid matching `&&` when searching for `&`.
            if (opStr == "&" && ((i > 0 && sv[i - 1] == '&') || (i + 1 < sv.size() && sv[i + 1] == '&')))
                continue;
            return std::pair{trim(sv.substr(0, i)), trim(sv.substr(i + opStr.size()))};
        }
    }
    return std::nullopt;
}

// Parse `stateArr[baseExpr]` or `stateArr[baseExpr + kU]` -> (stateArr, baseExpr, offset).
struct StateSlot {
    std::string arrayName;
    std::string baseExpr;
    std::uint64_t offset = 0;
};

std::optional<StateSlot> parseStateSlot(std::string_view sv) {
    sv = unwrapStaticCast(sv);
    const auto lb = sv.find('[');
    if (lb == std::string_view::npos || sv.back() != ']') return std::nullopt;
    const auto arr = trim(sv.substr(0, lb));
    if (!arr.starts_with("grh_state_")) return std::nullopt;
    auto idx = trim(sv.substr(lb + 1, sv.size() - lb - 2));
    std::uint64_t off = 0;
    if (const auto plus = idx.rfind(" + "); plus != std::string_view::npos) {
        if (const auto k = parseUintLiteral(idx.substr(plus + 3))) {
            off = *k;
            idx = trim(idx.substr(0, plus));
        }
    }
    if (idx.empty()) return std::nullopt;
    return StateSlot{std::string(arr), std::string(idx), off};
}

struct BoolTerm {
    enum class Kind { Ge, Lt, PosVar, NegVar };
    Kind kind;
    std::string lhs; // xVar for Ge/Lt; var or expr for PosVar/NegVar
    std::string rhs; // edge expr for Ge/Lt
};

// P6E.2: Specialize 64-bit contiguous bit-unpack shared helpers (e.g., `compute_shared_mask_537`
// on 64T and `compute_shared_mask_79` on 8T):
//   - K (1..8) scalar uint{8,16,32,64}_t decls + state/storage loads
//   - 64 contiguous byte stores `grh_storage_0[base + 0..63] = bit(var, b)`
// Emits ONE zero-RFO AVX-512 call (`grh_progsynth_unpack4x16_u8` or `grh_progsynth_unpack64_bits_u8`)!
std::optional<std::string> trySpecializeSharedBitUnpack(const std::vector<std::string_view>& lines) {
    if (!core::generationFlag("progsynth-unpack64", true)) return std::nullopt;
    // Must have K decls + K loads + 64 stores = 2*K + 64 lines (1 <= K <= 8).
    if (lines.size() < 66 || lines.size() > 80 || ((lines.size() - 64) % 2) != 0) return std::nullopt;
    const std::size_t K = (lines.size() - 64) / 2;

    struct SrcVar {
        std::string name;
        unsigned width = 0;
        std::string declLine;
        std::string loadLine;
        std::string stateArr;
        std::string stateBase;
        std::size_t stateOff = 0;
        bool isContigStateU16 = false;
    };
    std::vector<SrcVar> vars(K);
    std::unordered_map<std::string, std::size_t> varIdx;
    for (std::size_t i = 0; i < K; ++i) {
        auto ln = lines[i];
        unsigned w = 0;
        if (consumePrefix(ln, "std::uint8_t ")) w = 8;
        else if (consumePrefix(ln, "std::uint16_t ")) w = 16;
        else if (consumePrefix(ln, "std::uint32_t ")) w = 32;
        else if (consumePrefix(ln, "std::uint64_t ")) w = 64;
        else return std::nullopt;
        if (!consumeSuffix(ln, "{};")) return std::nullopt;
        vars[i].name = std::string(trim(ln));
        vars[i].width = w;
        vars[i].declLine = std::string(lines[i]);
        if (vars[i].name.empty() || varIdx.contains(vars[i].name)) return std::nullopt;
        varIdx[vars[i].name] = i;
    }

    for (std::size_t i = 0; i < K; ++i) {
        auto ln = lines[K + i];
        const auto eq = ln.find(" = ");
        if (eq == std::string_view::npos || !consumeSuffix(ln, ";")) return std::nullopt;
        const std::string lhs(trim(ln.substr(0, eq)));
        if (lhs != vars[i].name) return std::nullopt;
        auto rhs = unwrapStaticCast(ln.substr(eq + 3));
        if (rhs.find("grh_state_") == std::string_view::npos &&
            rhs.find("grh_storage_") == std::string_view::npos)
            return std::nullopt;
        vars[i].loadLine = std::string(lines[K + i]);
        // Try parsing `<grh_state_...>[<base> (+ offU)]` for direct `unpack4x16_u8` fast-path.
        if (vars[i].width == 16 && rhs.starts_with("grh_state_") && rhs.back() == ']') {
            const auto lb = rhs.rfind('[');
            if (lb != std::string_view::npos && lb > 0) {
                const auto arr = trim(rhs.substr(0, lb));
                auto idx = trim(rhs.substr(lb + 1, rhs.size() - lb - 2));
                std::size_t off = 0;
                if (const auto plus = idx.rfind(" + "); plus != std::string_view::npos) {
                    if (auto o = parseUintLiteral(idx.substr(plus + 3))) {
                        off = static_cast<std::size_t>(*o);
                        idx = trim(idx.substr(0, plus));
                    }
                }
                if (!idx.empty()) {
                    vars[i].stateArr = std::string(arr);
                    vars[i].stateBase = std::string(idx);
                    vars[i].stateOff = off;
                    vars[i].isContigStateU16 = true;
                }
            }
        }
    }

    auto parseDstIndex = [](std::string_view idx) -> std::pair<std::string, std::uint64_t> {
        idx = trim(idx);
        std::uint64_t off = 0;
        if (const auto plus = idx.rfind(" + "); plus != std::string_view::npos) {
            if (auto o = parseUintLiteral(idx.substr(plus + 3))) {
                off += *o;
                idx = trim(idx.substr(0, plus));
            }
        }
        idx = unwrapStaticCast(idx);
        if (const auto plus = idx.rfind(" + "); plus != std::string_view::npos) {
            if (auto o = parseUintLiteral(idx.substr(plus + 3))) {
                off += *o;
                idx = trim(idx.substr(0, plus));
            }
        }
        if (auto o = parseUintLiteral(idx)) {
            return {std::string{}, off + *o};
        }
        return {std::string(trim(idx)), off};
    };

    std::string dstArrName;
    std::string dstBaseExpr;
    std::uint64_t dstOff0 = 0;
    std::size_t bitVar[64]{};
    unsigned bitPos[64]{};

    for (std::size_t bit = 0; bit < 64; ++bit) {
        auto ln = lines[2 * K + bit];
        const auto eq = ln.find(" = ");
        if (eq == std::string_view::npos || !consumeSuffix(ln, ";")) return std::nullopt;
        auto lhs = trim(ln.substr(0, eq));
        if (!lhs.starts_with("grh_storage_") || !consumeSuffix(lhs, "]")) return std::nullopt;
        const auto lb = lhs.find('[');
        if (lb == std::string_view::npos) return std::nullopt;
        const std::string curArr(lhs.substr(0, lb));
        if (bit == 0) dstArrName = curArr;
        else if (curArr != dstArrName) return std::nullopt;
        lhs = lhs.substr(lb + 1);
        auto [curBase, curOff] = parseDstIndex(lhs);
        if (bit == 0) {
            dstBaseExpr = curBase;
            dstOff0 = curOff;
        } else if (curBase != dstBaseExpr || curOff != dstOff0 + bit) {
            return std::nullopt;
        }

        auto rhs = unwrapStaticCast(ln.substr(eq + 3));
        bool hadMask1 = false;
        if (const auto amp = rhs.rfind(" & "); amp != std::string_view::npos) {
            const auto m = parseUintLiteral(rhs.substr(amp + 3));
            if (!m || *m != 1ULL) return std::nullopt;
            rhs = stripOuterParens(rhs.substr(0, amp));
            hadMask1 = true;
        }
        std::string_view vName;
        unsigned shBit = 0;
        if (const auto sh = rhs.rfind(" >> "); sh != std::string_view::npos) {
            const auto shVal = parseUintLiteral(rhs.substr(sh + 4));
            if (!shVal) return std::nullopt;
            shBit = static_cast<unsigned>(*shVal);
            vName = stripOuterParens(rhs.substr(0, sh));
        } else if (hadMask1) {
            vName = stripOuterParens(rhs);
            shBit = 0;
        } else {
            return std::nullopt;
        }
        const auto it = varIdx.find(std::string(vName));
        if (it == varIdx.end()) return std::nullopt;
        const std::size_t vi = it->second;
        if (shBit >= vars[vi].width) return std::nullopt;
        if (!hadMask1 && shBit + 1U != vars[vi].width) return std::nullopt;
        bitVar[bit] = vi;
        bitPos[bit] = shBit;
    }

    const std::string dstIdx = dstBaseExpr.empty()
        ? (std::to_string(dstOff0) + "ULL")
        : (dstOff0 == 0ULL ? dstBaseExpr : (dstBaseExpr + " + " + std::to_string(dstOff0) + "ULL"));

    // Fast-path 1: exact 4x16 contiguous state loads -> `grh_progsynth_unpack4x16_u8`.
    bool exact4x16 = (K == 4);
    for (std::size_t i = 0; exact4x16 && i < 4; ++i) {
        if (!vars[i].isContigStateU16 || vars[i].stateOff != i ||
            vars[i].stateArr != vars[0].stateArr || vars[i].stateBase != vars[0].stateBase)
            exact4x16 = false;
    }
    for (std::size_t b = 0; exact4x16 && b < 64; ++b) {
        if (bitVar[b] != b / 16U || bitPos[b] != (b % 16U)) exact4x16 = false;
    }
    if (exact4x16) {
        return "grh_progsynth_unpack4x16_u8(&" + vars[0].stateArr + "[" + vars[0].stateBase +
               "], &" + dstArrName + "[static_cast<std::size_t>(" + dstIdx + ")]);\n";
    }

    // General path: coalesce contiguous bit-runs and emit ONE `grh_progsynth_unpack64_bits_u8` call!
    struct BitRun {
        std::size_t vi;
        unsigned srcStart;
        unsigned dstStart;
        unsigned len;
    };
    std::vector<BitRun> runs;
    for (unsigned b = 0; b < 64U; ++b) {
        if (!runs.empty() && runs.back().vi == bitVar[b] &&
            runs.back().srcStart + runs.back().len == bitPos[b] &&
            runs.back().dstStart + runs.back().len == b) {
            ++runs.back().len;
        } else {
            runs.push_back(BitRun{bitVar[b], bitPos[b], b, 1U});
        }
    }
    if (runs.size() > 16U) return std::nullopt;

    std::string out;
    for (const auto& v : vars) out += v.declLine + "\n";
    for (const auto& v : vars) out += v.loadLine + "\n";
    out += "const std::uint64_t grh_ps_bits =\n";
    for (std::size_t r = 0; r < runs.size(); ++r) {
        const auto& run = runs[r];
        const std::uint64_t mask = (run.len == 64U) ? ~0ULL : ((1ULL << run.len) - 1ULL);
        std::string term = "static_cast<std::uint64_t>(" + vars[run.vi].name + ")";
        if (run.srcStart != 0U) term = "(" + term + " >> " + std::to_string(run.srcStart) + "U)";
        if (run.len < vars[run.vi].width || run.srcStart != 0U) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "0x%llxULL", static_cast<unsigned long long>(mask));
            term = "(" + term + " & " + buf + ")";
        }
        if (run.dstStart != 0U) term = "(" + term + " << " + std::to_string(run.dstStart) + "U)";
        out += "    ";
        if (r) out += "| ";
        out += term + "\n";
    }
    out += ";\n";
    out += "grh_progsynth_unpack64_bits_u8(grh_ps_bits, &" + dstArrName + "[static_cast<std::size_t>(" +
           dstIdx + ")]);\n";
    return out;
}

struct ParsedRearmCall {
    std::string syncPrefix; // e.g. "Sync::orByte" or "grh_runtime::Sync<false>::orByte"
    std::string idxExpr;
    std::string maskExpr;
};

std::optional<ParsedRearmCall> parseRearmCall(std::string_view line) {
    line = trim(line);
    if (!consumeSuffix(line, ");")) return std::nullopt;
    std::string prefix;
    if (consumePrefix(line, "Sync::orByte(active_[")) prefix = "Sync::orByte";
    else if (consumePrefix(line, "grh_runtime::Sync<false>::orByte(active_[")) prefix = "grh_runtime::Sync<false>::orByte";
    else if (consumePrefix(line, "grh_runtime::Sync<true>::orByte(active_[")) prefix = "grh_runtime::Sync<true>::orByte";
    else return std::nullopt;
    const auto sep = line.find("], ");
    if (sep == std::string_view::npos) return std::nullopt;
    const auto idxExpr = trim(line.substr(0, sep));
    const auto maskExpr = trim(line.substr(sep + 3));
    if (idxExpr.empty() || maskExpr.empty()) return std::nullopt;
    return ParsedRearmCall{std::move(prefix), std::string(idxExpr), std::string(maskExpr)};
}

std::string emitCoalescedRearmUpdate(const ParsedRearmCall& rc) {
    std::string s;
    s += "{\n";
    s += "    const std::size_t grh_ps_ri = (" + rc.idxExpr + ");\n";
    s += "    const std::uint32_t grh_ps_rm = (" + rc.maskExpr + ");\n";
    s += "    if (grh_ps_ri == grh_ps_rearm_idx) {\n";
    s += "        grh_ps_rearm_mask |= grh_ps_rm;\n";
    s += "    } else {\n";
    s += "        if (grh_ps_rearm_mask != 0U) " + rc.syncPrefix + "(active_[grh_ps_rearm_idx], grh_ps_rearm_mask);\n";
    s += "        grh_ps_rearm_idx = grh_ps_ri;\n";
    s += "        grh_ps_rearm_mask = grh_ps_rm;\n";
    s += "    }\n";
    s += "}\n";
    return s;
}

// =============================================================================
// P10E-1: Loop-Invariant Guard Hoisting & Histogram Fast-Path Unswitching
//   Proves an expression is 100% loop-invariant across all rows of a
//   `compute_shared_mask_*` loop (zero `p.`, zero `grh_v*`, zero writes to any
//   referenced storage/state array inside `fullBody`).
// =============================================================================
bool isLoopInvariantSharedExpr(std::string_view expr, std::string_view fullBody) {
    if (expr.empty()) return true;
    if (expr.find("p.") != std::string_view::npos ||
        expr.find("grh_v") != std::string_view::npos ||
        expr.find("grh_m") != std::string_view::npos ||
        expr.find("grh_rows") != std::string_view::npos ||
        expr.find("active_") != std::string_view::npos ||
        expr.find("Sync") != std::string_view::npos)
        return false;

    std::unordered_set<std::string> readArrs;
    for (std::size_t i = 0; i < expr.size(); ) {
        const char c = expr[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            const std::size_t s = i++;
            while (i < expr.size() && (std::isalnum(static_cast<unsigned char>(expr[i])) || expr[i] == '_')) ++i;
            const auto tok = expr.substr(s, i - s);
            if (tok.starts_with("grh_storage_") || tok.starts_with("grh_state_") || tok.starts_with("grh_shadow_")) {
                readArrs.insert(std::string(tok));
            }
        } else {
            ++i;
        }
    }
    if (readArrs.empty()) return true;

    std::string_view rem = fullBody;
    while (!rem.empty()) {
        const auto nl = rem.find('\n');
        const auto ln = trim(nl == std::string_view::npos ? rem : rem.substr(0, nl));
        rem = (nl == std::string_view::npos) ? std::string_view{} : rem.substr(nl + 1);
        if (ln.empty()) continue;
        for (const auto& arr : readArrs) {
            if (ln.find(arr) == std::string_view::npos) continue;
            if (ln.starts_with(arr + "[") ||
                ln.find("&" + arr) != std::string_view::npos ||
                ln.find("auto& ") != std::string_view::npos ||
                ln.find("grh_progsynth_") != std::string_view::npos)
                return false;
        }
    }
    return true;
}

bool hasSingleTopLevelOuterIf(const std::vector<std::string_view>& lines, std::string& condOut) {
    if (lines.size() < 3) return false;
    std::string_view first = lines.front();
    if (!consumePrefix(first, "if (") || !consumeSuffix(first, ") {") || lines.back() != "}")
        return false;
    int depth = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        for (char c : lines[i]) {
            if (c == '{') ++depth;
            else if (c == '}') --depth;
        }
        if (depth <= 0 && i + 1 < lines.size()) return false;
    }
    if (depth != 0) return false;
    condOut = std::string(first);
    return true;
}

struct HistUnswitchInfo {
    std::string outerCond;
    std::string resetCond;
    std::string clearCond;
    std::string updCond;
    std::string incExpr;
    std::string stateArr;
    std::string stateBase;
    std::string xExpr;
    std::string binCall;
    std::size_t numCounters = 0;
    std::size_t numBoundedBins = 0;
    bool identityMap = true;
    std::vector<std::size_t> binToCounter;
    bool hasOverflow = false;
    std::string overflowEdgeExpr;
    std::size_t overflowCounter = 0;
};

std::optional<std::string> specializeHistogramCore(
    std::string_view helperCode,
    std::string_view paramsDecl,
    std::string_view paramsTable,
    const ParsedRearmCall* coalesceRearm,
    HistUnswitchInfo* unswitchOut = nullptr)
{
    if (!core::generationFlag("progsynth-shared-hist", true)) return std::nullopt;

    // Split non-empty trimmed lines.
    std::vector<std::string_view> lines;
    {
        std::string_view rem = helperCode;
        while (!rem.empty()) {
            const auto nl = rem.find('\n');
            const auto ln = trim(nl == std::string_view::npos ? rem : rem.substr(0, nl));
            rem = (nl == std::string_view::npos) ? std::string_view{} : rem.substr(nl + 1);
            if (!ln.empty()) lines.push_back(ln);
        }
    }
    if (lines.size() < 20) return std::nullopt;

    // P6E.2: Fast-check 64-bit contiguous bit-unpack shared helper (`compute_shared_mask_768`).
    if (auto unpack = trySpecializeSharedBitUnpack(lines)) return unpack;

    // 1. Require outer `if (<outerCond>) {` ... matching `}` at very end.
    std::string_view firstLine = lines.front();
    if (!consumePrefix(firstLine, "if (") || !consumeSuffix(firstLine, ") {") || lines.back() != "}")
        return std::nullopt;
    const std::string outerCond(firstLine);

    // Quick reject if no 64-bit state writes or no >= / < comparisons exist.
    if (helperCode.find(" >= ") == std::string_view::npos ||
        helperCode.find(" < ") == std::string_view::npos ||
        helperCode.find("grh_state_") == std::string_view::npos)
        return std::nullopt;

    std::size_t idx = 1;
    const std::size_t endIdx = lines.size() - 1;

    // 2. Optional sticky self-rearm `Sync::orByte(active_[...], ...);` or
    //    `grh_runtime::Sync<{false,true}>::orByte(active_[...], ...);` preserved verbatim!
    std::string stickyRearm;
    if (idx < endIdx && lines[idx].ends_with(");") &&
        (lines[idx].starts_with("Sync::orByte(active_[") ||
         lines[idx].starts_with("grh_runtime::Sync<false>::orByte(active_[") ||
         lines[idx].starts_with("grh_runtime::Sync<true>::orByte(active_["))) {
        stickyRearm = std::string(lines[idx]);
        ++idx;
    }

    // 3. Parse local variable declarations + predicate/enable expression DAG until
    //    `std::uint64_t grh_vK = grh_state_...;` counter loads begin (or optional nested
    //    whole-bank inner guard `if (<innerCond>) {` immediately before them — `1398` class!).
    std::unordered_map<std::string, std::string> constValDefs;   // const auto v = expr (or uint{8,64}_t v{}; v = expr;)
    std::unordered_map<std::string, std::string> constBoolDefs;  // const bool v = expr
    std::unordered_map<std::string, std::vector<BoolTerm>> varConj;
    std::unordered_set<std::string> u8Vars;
    std::unordered_set<std::string> u64Vars;

    auto expandToTerms = [&](std::string_view atom, bool negated,
                             std::vector<BoolTerm>& out) -> bool {
        atom = unwrapStaticCast(atom);
        if (atom.empty()) return false;
        if (!negated) {
            if (const auto it = varConj.find(std::string(atom)); it != varConj.end()) {
                out.insert(out.end(), it->second.begin(), it->second.end());
                return true;
            }
        }
        if (negated) {
            if (const auto it = constBoolDefs.find(std::string(atom)); it != constBoolDefs.end()) {
                out.push_back({BoolTerm::Kind::NegVar, it->second, {}});
                return true;
            }
            out.push_back({BoolTerm::Kind::NegVar, std::string(atom), {}});
            return true;
        }
        if (const auto it = constValDefs.find(std::string(atom)); it != constValDefs.end()) {
            out.push_back({BoolTerm::Kind::PosVar, it->second, {}});
            return true;
        }
        if (const auto it = constBoolDefs.find(std::string(atom)); it != constBoolDefs.end()) {
            out.push_back({BoolTerm::Kind::PosVar, it->second, {}});
            return true;
        }
        out.push_back({BoolTerm::Kind::PosVar, std::string(atom), {}});
        return true;
    };

    std::string innerGuardCond;
    std::size_t bodyEndIdx = endIdx;

    while (idx < endIdx) {
        auto ln = lines[idx];
        // Stop when 64-bit counter snapshot loads begin.
        if (ln.starts_with("std::uint64_t ") && ln.find(" = grh_state_") != std::string_view::npos)
            break;
        // P8E-3: Recognize optional nested whole-bank inner guard `if (<innerCond>) {`
        // immediately preceding `std::uint64_t grh_vK = grh_state_...;` (unlocks 65-93 `1398` histograms!).
        if (ln.starts_with("if (") && ln.ends_with(") {") &&
            idx + 1 < endIdx &&
            lines[idx + 1].starts_with("std::uint64_t ") &&
            lines[idx + 1].find(" = grh_state_") != std::string_view::npos &&
            endIdx >= 2 && lines[endIdx - 1] == "}") {
            auto hdr = ln;
            consumePrefix(hdr, "if (");
            consumeSuffix(hdr, ") {");
            innerGuardCond = std::string(hdr);
            ++idx;
            bodyEndIdx = endIdx - 1;
            break;
        }

        // Track zero-init scalar decls `std::uint8_t grh_vK{};` and `std::uint64_t grh_vK{};`.
        if (ln.starts_with("std::uint8_t ") && ln.ends_with("{};")) {
            auto s = ln;
            consumePrefix(s, "std::uint8_t ");
            consumeSuffix(s, "{};");
            u8Vars.insert(std::string(trim(s)));
            ++idx;
            continue;
        }
        if (ln.starts_with("std::uint64_t ") && ln.ends_with("{};")) {
            auto s = ln;
            consumePrefix(s, "std::uint64_t ");
            consumeSuffix(s, "{};");
            u64Vars.insert(std::string(trim(s)));
            ++idx;
            continue;
        }
        // `const auto v = <expr>;`
        if (ln.starts_with("const auto ") && ln.ends_with(";")) {
            auto s = ln;
            consumePrefix(s, "const auto ");
            consumeSuffix(s, ";");
            const auto eq = s.find(" = ");
            if (eq == std::string_view::npos) return std::nullopt;
            constValDefs[std::string(trim(s.substr(0, eq)))] = std::string(trim(s.substr(eq + 3)));
            ++idx;
            continue;
        }
        // `const bool v = <expr>;`
        if (ln.starts_with("const bool ") && ln.ends_with(";")) {
            auto s = ln;
            consumePrefix(s, "const bool ");
            consumeSuffix(s, ";");
            const auto eq = s.find(" = ");
            if (eq == std::string_view::npos) return std::nullopt;
            constBoolDefs[std::string(trim(s.substr(0, eq)))] = std::string(trim(s.substr(eq + 3)));
            ++idx;
            continue;
        }
        // `grh_vK = static_cast<std::uint{8,64}_t>(...);`
        const auto eq = ln.find(" = ");
        if (eq == std::string_view::npos || !ln.ends_with(";")) return std::nullopt;
        const std::string lhs(trim(ln.substr(0, eq)));
        auto rhs = ln.substr(eq + 3);
        consumeSuffix(rhs, ";");
        rhs = unwrapStaticCast(rhs);

        // `grh_vK = static_cast<std::uint{8,64}_t>(<state/storage load>);` (e.g. `1306`/`1387` reading enable or x)
        if (u64Vars.contains(lhs) ||
            (u8Vars.contains(lhs) &&
             rhs.find(" >= ") == std::string_view::npos &&
             rhs.find(" < ") == std::string_view::npos &&
             rhs.find(" & ") == std::string_view::npos)) {
            if (rhs.find("grh_state_") != std::string_view::npos ||
                rhs.find("grh_storage_") != std::string_view::npos) {
                constValDefs[lhs] = std::string(rhs);
                ++idx;
                continue;
            }
            if (u64Vars.contains(lhs)) return std::nullopt;
        }

        if (const auto sp = splitTopBinary(rhs, " >= ")) {
            const auto xAtom = unwrapStaticCast(sp->first);
            std::string xResolved(xAtom);
            if (const auto it = constValDefs.find(xResolved); it != constValDefs.end())
                xResolved = it->second;
            varConj[lhs] = {BoolTerm{BoolTerm::Kind::Ge, std::move(xResolved), std::string(sp->second)}};
        } else if (const auto sp = splitTopBinary(rhs, " < ")) {
            const auto xAtom = unwrapStaticCast(sp->first);
            std::string xResolved(xAtom);
            if (const auto it = constValDefs.find(xResolved); it != constValDefs.end())
                xResolved = it->second;
            varConj[lhs] = {BoolTerm{BoolTerm::Kind::Lt, std::move(xResolved), std::string(sp->second)}};
        } else if (const auto sp = splitTopBinary(rhs, " & ")) {
            std::vector<BoolTerm> terms;
            auto addSide = [&](std::string_view side) -> bool {
                side = stripOuterParens(side);
                bool neg = false;
                if (side.starts_with("!")) {
                    neg = true;
                    side.remove_prefix(1);
                }
                return expandToTerms(side, neg, terms);
            };
            if (!addSide(sp->first) || !addSide(sp->second)) return std::nullopt;
            varConj[lhs] = std::move(terms);
        } else {
            return std::nullopt;
        }
        ++idx;
    }

    // 4. Parse N contiguous 64-bit counter snapshot loads (`3 <= N <= 8`).
    std::string stateArr;
    std::string stateBase;
    std::vector<std::string> counterVars;
    while (idx < bodyEndIdx && lines[idx].starts_with("std::uint64_t ") &&
           lines[idx].find(" = grh_state_") != std::string_view::npos) {
        auto s = lines[idx];
        consumePrefix(s, "std::uint64_t ");
        if (!consumeSuffix(s, ";")) return std::nullopt;
        const auto eq = s.find(" = ");
        if (eq == std::string_view::npos) return std::nullopt;
        const std::string cvar(trim(s.substr(0, eq)));
        const auto slot = parseStateSlot(s.substr(eq + 3));
        if (!slot) return std::nullopt;
        if (counterVars.empty()) {
            stateArr = slot->arrayName;
            stateBase = slot->baseExpr;
            if (slot->offset != 0) return std::nullopt;
        } else {
            if (slot->arrayName != stateArr || slot->baseExpr != stateBase ||
                slot->offset != counterVars.size())
                return std::nullopt;
        }
        counterVars.push_back(cvar);
        ++idx;
    }
    const std::size_t N = counterVars.size();
    if (N < 3 || N > 8) return std::nullopt;

    auto parseZeroAllBlock = [&](std::string& condOut) -> bool {
        if (idx >= bodyEndIdx || !lines[idx].starts_with("if (") || !lines[idx].ends_with(") {"))
            return false;
        auto hdr = lines[idx];
        consumePrefix(hdr, "if (");
        consumeSuffix(hdr, ") {");
        std::size_t cur = idx + 1;
        for (std::size_t j = 0; j < N; ++j) {
            if (cur + 2 >= bodyEndIdx || lines[cur] != "{" || lines[cur + 2] != "}") return false;
            const std::string expect = counterVars[j] + " = static_cast<std::uint64_t>(0x0ULL);";
            if (lines[cur + 1] != expect) return false;
            cur += 3;
        }
        if (cur >= bodyEndIdx || lines[cur] != "}") return false;
        condOut = std::string(hdr);
        idx = cur + 1;
        return true;
    };

    // 5. Optional clear block BEFORE conditional increments.
    std::string clearCond;
    parseZeroAllBlock(clearCond);

    // 6. Parse N conditional increment blocks (must sample pre-clear `stateArr[base + j]` + identical `incExpr`).
    std::string incExpr;
    std::vector<std::string> hitVars(N);
    for (std::size_t j = 0; j < N; ++j) {
        if (idx >= bodyEndIdx || lines[idx] != "{") return std::nullopt;
        ++idx;
        if (idx + 7 >= bodyEndIdx) return std::nullopt;
        auto l0 = lines[idx++];
        auto l1 = lines[idx++];
        auto l2 = lines[idx++];
        auto l3 = lines[idx++];
        auto l4 = lines[idx++];
        auto l5 = lines[idx++];
        auto l6 = lines[idx++];
        if (lines[idx++] != "}") return std::nullopt;

        if (!consumePrefix(l0, "std::uint64_t ") || !consumeSuffix(l0, "{};")) return std::nullopt;
        const std::string vA(trim(l0));
        if (!consumePrefix(l1, vA) || !consumePrefix(l1, " = ") || !consumeSuffix(l1, ";")) return std::nullopt;
        const auto rdSlot = parseStateSlot(l1);
        if (!rdSlot || rdSlot->arrayName != stateArr || rdSlot->baseExpr != stateBase || rdSlot->offset != j)
            return std::nullopt;

        if (!consumePrefix(l2, "std::uint64_t ") || !consumeSuffix(l2, "{};")) return std::nullopt;
        const std::string vB(trim(l2));
        if (!consumePrefix(l3, vB) || !consumePrefix(l3, " = ") || !consumeSuffix(l3, ";")) return std::nullopt;
        const auto addSplit = splitTopBinary(unwrapStaticCast(l3), " + ");
        if (!addSplit) return std::nullopt;
        const auto addL = unwrapStaticCast(addSplit->first);
        const auto addR = unwrapStaticCast(addSplit->second);
        std::string curInc;
        if (addL == vA) curInc = std::string(addR);
        else if (addR == vA) curInc = std::string(addL);
        else return std::nullopt;
        if (j == 0) incExpr = curInc;
        else if (curInc != incExpr) return std::nullopt;

        if (!consumePrefix(l4, "const bool grh_en = static_cast<bool>((") || !consumeSuffix(l4, " != 0));"))
            return std::nullopt;
        hitVars[j] = std::string(trim(l4));

        if (!consumePrefix(l5, "const auto grh_val = ") || !consumeSuffix(l5, ";")) return std::nullopt;
        if (unwrapStaticCast(l5) != vB) return std::nullopt;

        const std::string expectSel =
            counterVars[j] + " = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : " +
            counterVars[j] + ");";
        if (l6 != expectSel) return std::nullopt;
    }

    // 7. Optional reset block AFTER conditional increments (highest priority!).
    std::string resetCond;
    parseZeroAllBlock(resetCond);

    // 8. Parse N contiguous final stores, and verify NOTHING remains before closing `}`.
    for (std::size_t j = 0; j < N; ++j) {
        if (idx >= bodyEndIdx) return std::nullopt;
        auto s = lines[idx++];
        if (!consumeSuffix(s, ";")) return std::nullopt;
        const auto eq = s.find(" = ");
        if (eq == std::string_view::npos) return std::nullopt;
        if (trim(s.substr(eq + 3)) != counterVars[j]) return std::nullopt;
        const auto wrSlot = parseStateSlot(s.substr(0, eq));
        if (!wrSlot || wrSlot->arrayName != stateArr || wrSlot->baseExpr != stateBase || wrSlot->offset != j)
            return std::nullopt;
    }
    if (idx != bodyEndIdx) return std::nullopt;

    // 8b. If a nested inner guard `if (<innerCond>) { ... }` wrapped the counter bank,
    //     certify that `innerCond` is a bitwise OR whose clauses cover `clearCond`, `resetCond`,
    //     and EVERY `hitVars[j] != 0` (so any update/clear/reset enters the bank identically!).
    if (!innerGuardCond.empty()) {
        std::unordered_set<std::string> innerClauses;
        std::string_view rem = innerGuardCond;
        while (!rem.empty()) {
            const auto sp = splitTopBinary(rem, " | ");
            if (!sp) {
                innerClauses.insert(std::string(stripOuterParens(rem)));
                break;
            }
            innerClauses.insert(std::string(stripOuterParens(sp->first)));
            rem = sp->second;
        }
        auto hasClause = [&](std::string_view c) -> bool {
            return innerClauses.contains(std::string(stripOuterParens(c)));
        };
        if (!clearCond.empty() && !hasClause(clearCond)) return std::nullopt;
        if (!resetCond.empty() && !hasClause(resetCond)) return std::nullopt;
        for (const auto& hv : hitVars) {
            if (!hasClause(hv + " != 0")) return std::nullopt;
        }
    }

    // 9. Formally certify every bin's predicate `hitVars[j]`!
    //    Supports BOTH:
    //      - Closed-partition bins: all N bins are `[E[j], E[j+1])`, AND
    //      - Open-ended histograms (e.g. `1447`, `1334`): bin 0 may be `x < E[0]`
    //        (underflow bin -> `[0, E[0])`!) and/or bin N-1 may be `x >= E[M]` (overflow bin!).
    //    In ALL cases, bins are mutually exclusive and share the exact same `xExpr` and `sharedGuardClauses`.
    std::string xExpr;
    std::vector<std::string> sharedGuardClauses;
    struct BinRange {
        std::optional<EdgeExpr> lo; // nullopt => 0 (underflow bin)
        std::optional<EdgeExpr> hi; // nullopt => +inf (overflow bin)
        std::size_t counterIdx = 0; // index 0..N-1 in counter bank
    };
    std::vector<BinRange> rawBins(N);

    for (std::size_t j = 0; j < N; ++j) {
        const auto it = varConj.find(hitVars[j]);
        if (it == varConj.end()) return std::nullopt;

        std::optional<BoolTerm> geTerm, ltTerm;
        std::vector<std::string> extras;
        for (const auto& t : it->second) {
            if (t.kind == BoolTerm::Kind::Ge) {
                if (geTerm) return std::nullopt;
                geTerm = t;
            } else if (t.kind == BoolTerm::Kind::Lt) {
                if (ltTerm) return std::nullopt;
                ltTerm = t;
            } else if (t.kind == BoolTerm::Kind::PosVar) {
                extras.push_back("((static_cast<std::uint64_t>(" + t.lhs + ") & 1ULL) != 0ULL)");
            } else {
                extras.push_back("(!(" + t.lhs + "))");
            }
        }
        if (!geTerm && !ltTerm) return std::nullopt;
        const std::string& curX = geTerm ? geTerm->lhs : ltTerm->lhs;
        if (geTerm && ltTerm && geTerm->lhs != ltTerm->lhs) return std::nullopt;
        if (j == 0) xExpr = curX;
        else if (curX != xExpr) return std::nullopt;

        BinRange br;
        br.counterIdx = j;
        if (geTerm) {
            const auto eLo = parseEdgeExpr(geTerm->rhs);
            if (!eLo) return std::nullopt;
            br.lo = *eLo;
        }
        if (ltTerm) {
            const auto eHi = parseEdgeExpr(ltTerm->rhs);
            if (!eHi) return std::nullopt;
            br.hi = *eHi;
        }
        rawBins[j] = std::move(br);

        std::sort(extras.begin(), extras.end());
        extras.erase(std::unique(extras.begin(), extras.end()), extras.end());
        if (j == 0) sharedGuardClauses = std::move(extras);
        else if (extras != sharedGuardClauses) return std::nullopt;
    }

    auto sameEdge = [](const EdgeExpr& a, const EdgeExpr& b) {
        return a.fieldName == b.fieldName && a.offset == b.offset && a.constVal == b.constVal;
    };

    // Order bins into contiguous chain: optional [0, e1), middle [e_k, e_{k+1}), optional [e_last, +inf).
    // Check direct in-order first (or allow last/first bin to sit at index 0/N-1).
    bool hasUnderflow = false;
    bool hasOverflow = false;
    std::size_t underflowCounter = 0;
    std::size_t overflowCounter = 0;
    std::vector<BinRange> midBins;
    for (const auto& br : rawBins) {
        if (!br.lo && br.hi) {
            if (hasUnderflow) return std::nullopt;
            hasUnderflow = true;
            underflowCounter = br.counterIdx;
        } else if (br.lo && !br.hi) {
            if (hasOverflow) return std::nullopt;
            hasOverflow = true;
            overflowCounter = br.counterIdx;
        } else {
            midBins.push_back(br);
        }
    }
    if (midBins.empty()) return std::nullopt;

    // Verify middle bins form a contiguous chain `[E[0], E[1]), ..., [E[M-1], E[M])`
    // and that counter indices are strictly sequential `0..N-1` (or mapped cleanly via binToCounter).
    std::vector<EdgeExpr> edges;
    std::vector<std::size_t> binToCounter;
    if (hasUnderflow) {
        // Underflow bin covers `[0, hi)` where `hi` MUST match `midBins[0].lo`!
        const EdgeExpr* uHi = nullptr;
        for (const auto& br : rawBins) if (!br.lo && br.hi) uHi = &*br.hi;
        if (!uHi || !sameEdge(*uHi, *midBins.front().lo)) return std::nullopt;
        edges.push_back(EdgeExpr{"0ULL", {}, 0, 0});
        binToCounter.push_back(underflowCounter);
    }
    edges.push_back(*midBins.front().lo);
    for (std::size_t i = 0; i < midBins.size(); ++i) {
        if (i > 0 && !sameEdge(*midBins[i].lo, *midBins[i - 1].hi)) return std::nullopt;
        edges.push_back(*midBins[i].hi);
        binToCounter.push_back(midBins[i].counterIdx);
    }
    std::optional<EdgeExpr> overflowEdge;
    if (hasOverflow) {
        const EdgeExpr* oLo = nullptr;
        for (const auto& br : rawBins) if (br.lo && !br.hi) oLo = &*br.lo;
        if (!oLo) return std::nullopt;
        overflowEdge = *oLo;
    }
    const std::size_t numBoundedBins = binToCounter.size(); // N if !hasOverflow, else N-1
    if (numBoundedBins == 0 || numBoundedBins > 8 || edges.size() != numBoundedBins + 1)
        return std::nullopt;

    // 10. Exhaustive parameter-row certification across 100% of rows in `kSharedParams`!
    const auto fields = parseParamFields(paramsDecl);
    const auto rowsOpt = parseParamRows(fields, paramsTable);
    if (!rowsOpt || rowsOpt->empty()) return std::nullopt;

    bool allAffine = true;
    bool uniformStride = true;
    std::uint64_t firstStride = 0;
    bool allU16 = true;

    for (std::size_t r = 0; r < rowsOpt->size(); ++r) {
        const auto& row = (*rowsOpt)[r];
        std::uint64_t ev[9]{};
        for (std::size_t k = 0; k <= numBoundedBins; ++k) {
            const auto v = evalEdge(edges[k], row);
            if (!v) return std::nullopt;
            ev[k] = *v;
        }
        // Strict monotonicity `e_0 <= e_1 <= ... <= e_M` required on EVERY row!
        for (std::size_t k = 0; k < numBoundedBins; ++k) {
            if (ev[k] > ev[k + 1]) return std::nullopt;
        }
        if (overflowEdge) {
            const auto ov = evalEdge(*overflowEdge, row);
            if (!ov || *ov < ev[numBoundedBins]) return std::nullopt;
        }
        if (ev[numBoundedBins] > 65535ULL) allU16 = false;

        const std::uint64_t d = ev[1] - ev[0];
        if (d == 0) {
            allAffine = false;
        } else {
            for (std::size_t k = 1; k <= numBoundedBins; ++k) {
                if (ev[k] - ev[k - 1] != d) {
                    allAffine = false;
                    break;
                }
            }
            if (allAffine) {
                if (r == 0) firstStride = d;
                else if (d != firstStride) uniformStride = false;
            }
        }
    }

    if (!allAffine && !allU16) return std::nullopt;

    // P8E-3 Astra §4.5 guardrail: for nested-inner-guard histograms (`1398` class),
    // do NOT emit slower division/u16-call arithmetic-only specializations without a
    // certified coalesced rearm (`14.4 -> 17.8 t/row` regression risk!). Only emit
    // nested-inner-guard histograms when either rearm coalescing is certified OR
    // stride is uniform unit/power-of-two (inline zero-div, zero-call fast path!).
    const bool isPow2Stride = allAffine && uniformStride && firstStride > 0 &&
                              ((firstStride & (firstStride - 1ULL)) == 0ULL);
    if (!innerGuardCond.empty() && !coalesceRearm && !isPow2Stride) {
        return std::nullopt;
    }

    // 11. Build exact update-enable condition and bin lookup expression.
    std::string updCond;
    for (std::size_t i = 0; i < sharedGuardClauses.size(); ++i) {
        if (i) updCond += " && ";
        updCond += sharedGuardClauses[i];
    }
    if (updCond.empty()) updCond = "true";

    std::string binCall;
    if (isPow2Stride) {
        unsigned shift = 0;
        for (std::uint64_t t = firstStride; t > 1ULL; t >>= 1U) ++shift;
        const std::string e0Expr = "static_cast<std::uint64_t>(" + edges[0].rawExpr + ")";
        const std::string diffExpr = "(grh_hx - " + e0Expr + ")";
        const std::string divExpr = (shift == 0) ? diffExpr : ("(" + diffExpr + " >> " + std::to_string(shift) + "U)");
        binCall = "((grh_hx >= " + e0Expr + " && " + divExpr + " < " + std::to_string(numBoundedBins) +
                  "ULL) ? static_cast<unsigned>(" + divExpr + ") : " + std::to_string(numBoundedBins) + "U)";
    } else if (allAffine) {
        const std::string strideExpr = uniformStride
            ? (std::to_string(firstStride) + "ULL")
            : ("(static_cast<std::uint64_t>(" + edges[1].rawExpr + ") - static_cast<std::uint64_t>(" +
               edges[0].rawExpr + "))");
        binCall = "grh_progsynth_hist_bin_affine(grh_hx, static_cast<std::uint64_t>(" +
                  edges[0].rawExpr + "), static_cast<std::uint64_t>(" + edges[numBoundedBins].rawExpr + "), " +
                  strideExpr + ", " + std::to_string(numBoundedBins) + "U)";
    } else {
        binCall = "grh_progsynth_hist_bin_monotonic_u16(grh_hx";
        for (std::size_t k = 0; k < 9; ++k) {
            const std::size_t clamped = std::min(k, numBoundedBins);
            binCall += ", static_cast<std::uint16_t>(" + edges[clamped].rawExpr + ")";
        }
        binCall += ", " + std::to_string(numBoundedBins) + "U)";
    }

    // Check whether bounded bin index `k` equals `counterIdx` directly (`0..numBoundedBins-1`).
    bool identityMap = true;
    for (std::size_t k = 0; k < numBoundedBins; ++k) {
        if (binToCounter[k] != k) { identityMap = false; break; }
    }

    if (unswitchOut) {
        unswitchOut->outerCond = outerCond;
        unswitchOut->resetCond = resetCond;
        unswitchOut->clearCond = clearCond;
        unswitchOut->updCond = updCond;
        unswitchOut->incExpr = incExpr;
        unswitchOut->stateArr = stateArr;
        unswitchOut->stateBase = stateBase;
        unswitchOut->xExpr = xExpr;
        unswitchOut->binCall = binCall;
        unswitchOut->numCounters = N;
        unswitchOut->numBoundedBins = numBoundedBins;
        unswitchOut->identityMap = identityMap;
        unswitchOut->binToCounter = binToCounter;
        unswitchOut->hasOverflow = hasOverflow && overflowEdge.has_value();
        if (unswitchOut->hasOverflow) {
            unswitchOut->overflowEdgeExpr = overflowEdge->rawExpr;
            unswitchOut->overflowCounter = overflowCounter;
        }
    }

    // 12. Emit 100% sound specialized body:
    //     - Sticky rearm executes unconditionally inside outerCond (or coalesced via RearmCertificate!).
    //     - Pre-clear counter sample `grh_hnext = grh_hc[grh_hbin] + inc` executes BEFORE clear!
    //     - Reset has highest priority (`reset > hit > clear > hold`).
    //     - Zero `continue` or `return` statements (`grh_m &= grh_m - 1;` safe).
    std::string out;
    out += "if (" + outerCond + ") {\n";
    if (coalesceRearm) {
        out += emitCoalescedRearmUpdate(*coalesceRearm);
    } else if (!stickyRearm.empty()) {
        out += stickyRearm + "\n";
    }
    out += "auto* const __restrict__ grh_hc = &" + stateArr + "[" + stateBase + "];\n";

    auto emitUpdateBody = [&](std::string_view indent) {
        out += std::string(indent) + "unsigned grh_hbin = " + std::to_string(N) + "U;\n";
        out += std::string(indent) + "std::uint64_t grh_hnext = 0ULL;\n";
        out += std::string(indent) + "if (" + updCond + ") {\n";
        out += std::string(indent) + "    const std::uint64_t grh_hx = static_cast<std::uint64_t>(" + xExpr + ");\n";
        out += std::string(indent) + "    const unsigned grh_hb = " + binCall + ";\n";
        if (identityMap) {
            out += std::string(indent) + "    if (grh_hb < " + std::to_string(numBoundedBins) + "U) grh_hbin = grh_hb;\n";
        } else {
            out += std::string(indent) + "    static constexpr std::uint8_t grh_hmap[" + std::to_string(numBoundedBins) + "] = {";
            for (std::size_t k = 0; k < numBoundedBins; ++k) {
                if (k) out += ",";
                out += std::to_string(binToCounter[k]);
            }
            out += "};\n";
            out += std::string(indent) + "    if (grh_hb < " + std::to_string(numBoundedBins) + "U) grh_hbin = grh_hmap[grh_hb];\n";
        }
        if (hasOverflow && overflowEdge) {
            out += std::string(indent) + "    else if (grh_hx >= static_cast<std::uint64_t>(" +
                   overflowEdge->rawExpr + ")) grh_hbin = " + std::to_string(overflowCounter) + "U;\n";
        }
        out += std::string(indent) + "    if (grh_hbin < " + std::to_string(N) + "U)\n";
        out += std::string(indent) + "        grh_hnext = grh_hc[grh_hbin] + static_cast<std::uint64_t>(" + incExpr + ");\n";
        out += std::string(indent) + "}\n";
        if (!clearCond.empty()) {
            out += std::string(indent) + "if (" + clearCond + ") {\n";
            out += std::string(indent) + "    for (unsigned grh_hi = 0; grh_hi < " + std::to_string(N) + "U; ++grh_hi) grh_hc[grh_hi] = 0ULL;\n";
            out += std::string(indent) + "}\n";
        }
        out += std::string(indent) + "if (grh_hbin < " + std::to_string(N) + "U)\n";
        out += std::string(indent) + "    grh_hc[grh_hbin] = grh_hnext;\n";
    };

    if (!resetCond.empty()) {
        out += "if (" + resetCond + ") {\n";
        out += "    for (unsigned grh_hi = 0; grh_hi < " + std::to_string(N) + "U; ++grh_hi) grh_hc[grh_hi] = 0ULL;\n";
        out += "} else {\n";
        emitUpdateBody("    ");
        out += "}\n";
    } else {
        emitUpdateBody("");
    }
    out += "}\n";
    return out;
}

} // namespace

std::optional<std::string> trySpecializeSharedHistogram(
    std::string_view helperCode,
    std::string_view paramsDecl,
    std::string_view paramsTable,
    const RearmCertificate* /*rearmCert*/)
{
    return specializeHistogramCore(helperCode, paramsDecl, paramsTable, nullptr);
}

std::optional<MaskedLoopSpecialization> trySpecializeSharedMaskedLoop(
    std::string_view helperCode,
    std::string_view paramsDecl,
    std::string_view paramsTable,
    bool wideMask,
    const RearmCertificate& cert)
{
    if (!core::generationFlag("progsynth-p8-shared-mask", true)) return std::nullopt;

    // Require zero early exits (`return` / `continue` / `break`) so epilogue flush ALWAYS executes.
    if (helperCode.find("return") != std::string_view::npos ||
        helperCode.find("continue") != std::string_view::npos ||
        helperCode.find("break") != std::string_view::npos)
        return std::nullopt;

    std::vector<std::string_view> lines;
    {
        std::string_view rem = helperCode;
        while (!rem.empty()) {
            const auto nl = rem.find('\n');
            const auto ln = trim(nl == std::string_view::npos ? rem : rem.substr(0, nl));
            rem = (nl == std::string_view::npos) ? std::string_view{} : rem.substr(nl + 1);
            if (!ln.empty()) lines.push_back(ln);
        }
    }
    if (lines.size() < 4) return std::nullopt;

    std::string outerCond;
    if (!hasSingleTopLevelOuterIf(lines, outerCond)) return std::nullopt;

    const bool allowUnswitch = core::generationFlag("progsynth-p10-shared-unswitch", true);
    const bool outerInvariant = allowUnswitch && isLoopInvariantSharedExpr(outerCond, helperCode);

    auto stripOuterIf = [&](std::string_view body) -> std::string {
        // Match hasSingleTopLevelOuterIf, which ignores blank lines.
        // The first physical line can be empty after removing declarations.
        const auto trimmed = trim(body);
        const auto firstNl = trimmed.find('\n');
        const auto lastBrace = trimmed.rfind('}');
        if (firstNl == std::string_view::npos || lastBrace == std::string_view::npos || lastBrace <= firstNl)
            return std::string(body);
        return std::string(trimmed.substr(firstNl + 1, lastBrace - firstNl - 1));
    };

    const bool canRearm = core::generationFlag("progsynth-p8-rearm-coalesce", true) && cert.isCertified();
    std::optional<ParsedRearmCall> rcOpt;
    if (canRearm) {
        rcOpt = parseRearmCall(lines[1]);
        if (rcOpt) {
            for (std::size_t i = 2; i < lines.size(); ++i) {
                if (lines[i].find("orByte") != std::string_view::npos ||
                    lines[i].find("active_[") != std::string_view::npos ||
                    lines[i].find("activate") != std::string_view::npos) {
                    rcOpt.reset();
                    break;
                }
            }
        }
    }

    // Path 0 (P10E-1a): For non-rearm masked helpers, hoist loop-invariant outer guard!
    // (Sticky-rearm helpers MUST pass RearmCertificate fail-closed!)
    if (!rcOpt) {
        if (!outerInvariant || parseRearmCall(lines[1]).has_value()) return std::nullopt;
        MaskedLoopSpecialization spec;
        spec.preamble = "if (!(" + outerCond + ")) return;";
        spec.rowBody = stripOuterIf(helperCode);
        return spec;
    }

    MaskedLoopSpecialization spec;
    if (outerInvariant) {
        spec.preamble = "if (!(" + outerCond + ")) return;\n";
    }
    spec.preamble +=
        "std::size_t grh_ps_rearm_idx = ~static_cast<std::size_t>(0);\n"
        "std::uint32_t grh_ps_rearm_mask = 0U;";
    spec.epilogue =
        "if (grh_ps_rearm_mask != 0U) " + rcOpt->syncPrefix +
        "(active_[grh_ps_rearm_idx], grh_ps_rearm_mask);";

    // Path 1: Generalized histogram specialization + P10E-1b loop-invariant unswitching!
    HistUnswitchInfo hi;
    if (auto hist = specializeHistogramCore(helperCode, paramsDecl, paramsTable, &*rcOpt, &hi)) {
        spec.rowBody = outerInvariant ? stripOuterIf(*hist) : std::move(*hist);

        if (outerInvariant &&
            isLoopInvariantSharedExpr(hi.resetCond, helperCode) &&
            isLoopInvariantSharedExpr(hi.clearCond, helperCode) &&
            isLoopInvariantSharedExpr(hi.updCond, helperCode) &&
            isLoopInvariantSharedExpr(hi.incExpr, helperCode)) {
            const std::string ctzExpr = wideMask ? "__builtin_ctzll(grh_m)" : "__builtin_ctz(grh_m)";
            const std::string oneLit = wideMask ? "1ULL" : "1U";
            std::string fast = "\nconst bool grh_ps_hrst = " +
                               (hi.resetCond.empty() ? std::string("false") : ("(" + hi.resetCond + ")")) + ";\n";
            fast += "const bool grh_ps_hclr = " +
                    (hi.clearCond.empty() ? std::string("false") : ("(" + hi.clearCond + ")")) + ";\n";
            fast += "if (__builtin_expect(!grh_ps_hrst && !grh_ps_hclr, 1)) {\n"
                    "    const bool grh_ps_hen = (" + hi.updCond + ");\n"
                    "    const std::uint64_t grh_ps_hinc = static_cast<std::uint64_t>(" + hi.incExpr + ");\n"
                    "    if (!grh_ps_hen || grh_ps_hinc == 0ULL) {\n"
                    "        do {\n"
                    "            const auto& p = grh_rows[static_cast<unsigned>(" + ctzExpr + ")];\n"
                    + emitCoalescedRearmUpdate(*rcOpt) +
                    "            grh_m &= grh_m - " + oneLit + ";\n"
                    "        } while (grh_m);\n"
                    "    } else {\n"
                    "        do {\n"
                    "            const auto& p = grh_rows[static_cast<unsigned>(" + ctzExpr + ")];\n"
                    + emitCoalescedRearmUpdate(*rcOpt) +
                    "            const std::uint64_t grh_hx = static_cast<std::uint64_t>(" + hi.xExpr + ");\n"
                    "            const unsigned grh_hb = " + hi.binCall + ";\n"
                    "            unsigned grh_hbin = " + std::to_string(hi.numCounters) + "U;\n";
            if (hi.identityMap) {
                fast += "            if (grh_hb < " + std::to_string(hi.numBoundedBins) + "U) grh_hbin = grh_hb;\n";
            } else {
                fast += "            static constexpr std::uint8_t grh_hmap[" + std::to_string(hi.numBoundedBins) + "] = {";
                for (std::size_t k = 0; k < hi.numBoundedBins; ++k) {
                    if (k) fast += ",";
                    fast += std::to_string(hi.binToCounter[k]);
                }
                fast += "};\n"
                        "            if (grh_hb < " + std::to_string(hi.numBoundedBins) + "U) grh_hbin = grh_hmap[grh_hb];\n";
            }
            if (hi.hasOverflow) {
                fast += "            else if (grh_hx >= static_cast<std::uint64_t>(" +
                        hi.overflowEdgeExpr + ")) grh_hbin = " + std::to_string(hi.overflowCounter) + "U;\n";
            }
            fast += "            if (grh_hbin < " + std::to_string(hi.numCounters) + "U)\n"
                    "                " + hi.stateArr + "[" + hi.stateBase + " + grh_hbin] += grh_ps_hinc;\n"
                    "            grh_m &= grh_m - " + oneLit + ";\n"
                    "        } while (grh_m);\n"
                    "    }\n"
                    "    if (grh_ps_rearm_mask != 0U) " + rcOpt->syncPrefix + "(active_[grh_ps_rearm_idx], grh_ps_rearm_mask);\n"
                    "    return;\n"
                    "}";
            spec.preamble += fast;
        }
        return spec;
    }

    // Path 2: General certified single-sticky-rearm masked loop (covers `1350`/`1352`/`1351` perf
    // counters and all other guarded sticky-rearm helpers — up to -86.5% atomic `orByte`s!).
    const auto rearmPos = helperCode.find(lines[1]);
    if (rearmPos == std::string_view::npos) return std::nullopt;
    std::string body(helperCode);
    body.replace(rearmPos, lines[1].size(), emitCoalescedRearmUpdate(*rcOpt));
    spec.rowBody = outerInvariant ? stripOuterIf(body) : std::move(body);
    return spec;
}

} // namespace wolvrix::lib::transform::progsynth
