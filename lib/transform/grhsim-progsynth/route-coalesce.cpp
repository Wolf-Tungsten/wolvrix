#include "transform/grhsim-progsynth/route-coalesce.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"
#include "transform/grhsim-emit/skeleton.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <optional>
#include <string_view>

namespace wolvrix::lib::transform::progsynth {
namespace {

constexpr std::string_view kLocalOrBytePrefix = "grh_runtime::Sync<false>::orByte(";

struct ParsedOrByte {
    std::string indent;
    std::string arrayName; // "grh_incoming_" or "active_"
    std::size_t index = 0;
    std::string expr;
};

struct ShiftExtract {
    std::string var;
    std::uint32_t shiftBits = 0; // multiple of 8 in [0, 56]
};

std::string_view trimSpaces(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::optional<ParsedOrByte> parseLocalOrByteLine(std::string_view rawLine) {
    const std::size_t firstNonWs = rawLine.find_first_not_of(" \t");
    if (firstNonWs == std::string_view::npos) return std::nullopt;
    std::string_view trimmed = rawLine.substr(firstNonWs);
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t' || trimmed.back() == '\r'))
        trimmed.remove_suffix(1);
    if (!trimmed.starts_with(kLocalOrBytePrefix) || !trimmed.ends_with(");"))
        return std::nullopt;

    std::string_view body = trimmed.substr(kLocalOrBytePrefix.size(),
                                           trimmed.size() - kLocalOrBytePrefix.size() - 2);
    // Match `(grh_incoming_|active_)[<digits>], <expr>`
    std::string_view arr;
    if (body.starts_with("grh_incoming_[")) {
        arr = "grh_incoming_";
    } else if (body.starts_with("active_[")) {
        arr = "active_";
    } else {
        return std::nullopt;
    }
    body.remove_prefix(arr.size() + 1); // drop "arr["
    const std::size_t closeBr = body.find(']');
    if (closeBr == std::string_view::npos) return std::nullopt;
    std::size_t idx = 0;
    const auto parsed = std::from_chars(body.data(), body.data() + closeBr, idx);
    if (parsed.ec != std::errc{} || parsed.ptr != body.data() + closeBr) return std::nullopt;
    body.remove_prefix(closeBr + 1);
    if (!body.starts_with(",")) return std::nullopt;
    body.remove_prefix(1);
    const std::string_view expr = trimSpaces(body);
    if (expr.empty()) return std::nullopt;
    // Guard against side effects or commas/semicolons inside expr (safety).
    if (expr.find(';') != std::string_view::npos) return std::nullopt;

    ParsedOrByte out;
    out.indent = std::string(rawLine.substr(0, firstNonWs));
    out.arrayName = std::string(arr);
    out.index = idx;
    out.expr = std::string(expr);
    return out;
}

// Recognize `static_cast<std::uint8_t>((<var>) >> <shift>)` with no trailing `& mask`
// where <var> is a plain identifier or `frame.<ident>` (e.g., `grh_active_mask_22679_858`).
std::optional<ShiftExtract> parseSimpleShiftExtract(std::string_view expr) {
    constexpr std::string_view kCast = "static_cast<std::uint8_t>(";
    if (!expr.starts_with(kCast) || !expr.ends_with(")")) return std::nullopt;
    std::string_view inner = trimSpaces(expr.substr(kCast.size(), expr.size() - kCast.size() - 1));
    const std::size_t shrPos = inner.rfind(">>");
    if (shrPos == std::string_view::npos) return std::nullopt;
    std::string_view lhs = trimSpaces(inner.substr(0, shrPos));
    std::string_view rhs = trimSpaces(inner.substr(shrPos + 2));
    if (lhs.size() >= 2 && lhs.front() == '(' && lhs.back() == ')')
        lhs = trimSpaces(lhs.substr(1, lhs.size() - 2));
    if (lhs.empty()) return std::nullopt;
    for (char c : lhs) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.';
        if (!ok) return std::nullopt;
    }
    // Strip optional U/u suffix on shift amount.
    if (!rhs.empty() && (rhs.back() == 'U' || rhs.back() == 'u')) rhs.remove_suffix(1);
    std::uint32_t shift = 0;
    const auto res = std::from_chars(rhs.data(), rhs.data() + rhs.size(), shift);
    if (res.ec != std::errc{} || res.ptr != rhs.data() + rhs.size()) return std::nullopt;
    if (shift > 56 || (shift % 8) != 0) return std::nullopt;
    return ShiftExtract{std::string(lhs), shift};
}

std::string combineByteExprs(const std::vector<std::string>& exprs) {
    if (exprs.size() == 1) return exprs[0];
    std::string combined;
    for (std::size_t i = 0; i < exprs.size(); ++i) {
        if (i) combined += " | ";
        combined += "static_cast<std::uint8_t>(" + exprs[i] + ")";
    }
    return "static_cast<std::uint8_t>(" + combined + ")";
}

void emitChunk(std::string& out,
               const std::string& indent,
               const std::string& arr,
               std::size_t baseIdx,
               std::span<const std::vector<std::string>> chunkExprs,
               RouteCoalesceStats& stats) {
    const std::size_t len = chunkExprs.size();
    std::size_t nStmts = 0;
    for (const auto& v : chunkExprs) nStmts += v.size();

    if (len == 1) {
        const std::string expr = combineByteExprs(chunkExprs[0]);
        out += indent + "grh_runtime::Sync<false>::orByte(" + arr + "[" + std::to_string(baseIdx) + "], " +
               expr + ");\n";
        if (nStmts > 1) {
            stats.statementsCoalesced += nStmts;
            stats.wordStoresEmitted += 1;
            stats.rmwsSaved += (nStmts - 1);
        }
        return;
    }

    // len is 2, 4, or 8. Check if every byte is a single simple shift extract
    // from the exact same uint64_t variable with consecutive shifts s, s+8, ..., s+8*(len-1)!
    bool directShift = true;
    std::string sharedVar;
    std::uint32_t baseShift = 0;
    for (std::size_t i = 0; i < len; ++i) {
        if (chunkExprs[i].size() != 1) {
            directShift = false;
            break;
        }
        const auto sh = parseSimpleShiftExtract(chunkExprs[i][0]);
        if (!sh) {
            directShift = false;
            break;
        }
        if (i == 0) {
            sharedVar = sh->var;
            baseShift = sh->shiftBits;
            if (baseShift + len * 8 > 64) {
                directShift = false;
                break;
            }
        } else if (sh->var != sharedVar || sh->shiftBits != baseShift + i * 8) {
            directShift = false;
            break;
        }
    }

    const char* fn = (len == 8) ? "grh_progsynth_or_u64"
                   : (len == 4) ? "grh_progsynth_or_u32"
                                : "grh_progsynth_or_u16";
    const char* ty = (len == 8) ? "std::uint64_t"
                   : (len == 4) ? "std::uint32_t"
                                : "std::uint16_t";

    std::string wordExpr;
    if (directShift) {
        if (baseShift == 0 && len == 8) {
            wordExpr = "static_cast<std::uint64_t>(" + sharedVar + ")";
        } else if (baseShift == 0) {
            wordExpr = "static_cast<" + std::string(ty) + ">(" + sharedVar + ")";
        } else {
            wordExpr = "static_cast<" + std::string(ty) + ">(static_cast<std::uint64_t>(" + sharedVar +
                       ") >> " + std::to_string(baseShift) + "U)";
        }
        ++stats.directShiftWordStores;
    } else {
        for (std::size_t i = 0; i < len; ++i) {
            if (i) wordExpr += " | ";
            const std::string bExpr = "static_cast<" + std::string(ty) + ">(static_cast<std::uint8_t>(" +
                                      combineByteExprs(chunkExprs[i]) + "))";
            if (i == 0) wordExpr += bExpr;
            else wordExpr += "(" + bExpr + " << " + std::to_string(i * 8) + "U)";
        }
    }

    out += indent + std::string(fn) + "(&" + arr + "[" + std::to_string(baseIdx) + "], " + wordExpr + ");\n";
    stats.statementsCoalesced += nStmts;
    stats.wordStoresEmitted += 1;
    stats.rmwsSaved += (nStmts - 1);
}

void flushRun(const std::vector<ParsedOrByte>& run, std::string& out, RouteCoalesceStats& stats) {
    if (run.empty()) return;
    // Fast path: 1 statement, nothing to coalesce.
    if (run.size() == 1) {
        const auto& r = run[0];
        out += r.indent + "grh_runtime::Sync<false>::orByte(" + r.arrayName + "[" +
               std::to_string(r.index) + "], " + r.expr + ");\n";
        return;
    }

    // Group by array name preserving first-seen array order; all Sync<false>::orByte
    // statements in the same straight-line run commute because bitwise OR is associative
    // and commutative, and `grh_incoming_` / `active_` are distinct non-aliasing arrays.
    std::vector<std::string> arrOrder;
    std::map<std::string, std::map<std::size_t, std::vector<std::string>>> byArr;
    const std::string& indent = run[0].indent;
    for (const auto& r : run) {
        if (!byArr.contains(r.arrayName)) arrOrder.push_back(r.arrayName);
        byArr[r.arrayName][r.index].push_back(r.expr);
    }

    for (const auto& arr : arrOrder) {
        const auto& idxMap = byArr[arr];
        std::vector<std::size_t> idxs;
        idxs.reserve(idxMap.size());
        for (const auto& [idx, _] : idxMap) idxs.push_back(idx);

        // Partition strictly contiguous runs (kMaxCoalesceGap == 0!) into 8 / 4 / 2 / 1 chunks.
        std::size_t pos = 0;
        while (pos < idxs.size()) {
            std::size_t end = pos + 1;
            while (end < idxs.size() && idxs[end] == idxs[end - 1] + 1) ++end;
            std::size_t cur = pos;
            while (cur < end) {
                const std::size_t rem = end - cur;
                const std::size_t chunk = (rem >= 8) ? 8 : (rem >= 4) ? 4 : (rem >= 2) ? 2 : 1;
                std::vector<std::vector<std::string>> exprs;
                exprs.reserve(chunk);
                for (std::size_t k = 0; k < chunk; ++k) exprs.push_back(idxMap.at(idxs[cur + k]));
                emitChunk(out, indent, arr, idxs[cur], exprs, stats);
                cur += chunk;
            }
            pos = end;
        }
    }
}

} // namespace

RouteCoalesceStats coalesceLocalOrBytesInCode(std::string& code) {
    RouteCoalesceStats stats;
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_ROUTE_COALESCE", true)) return stats;
    if (code.find(kLocalOrBytePrefix) == std::string::npos) return stats;

    std::string rewritten;
    rewritten.reserve(code.size());
    std::vector<ParsedOrByte> run;

    std::size_t pos = 0;
    bool changed = false;
    while (pos < code.size()) {
        const std::size_t nl = code.find('\n', pos);
        const std::size_t lineEnd = (nl == std::string::npos) ? code.size() : nl;
        const std::string_view line(code.data() + pos, lineEnd - pos);

        if (auto parsed = parseLocalOrByteLine(line)) {
            ++stats.localOrBytesSeen;
            run.push_back(std::move(*parsed));
        } else {
            if (!run.empty()) {
                const std::size_t beforeSaved = stats.rmwsSaved;
                flushRun(run, rewritten, stats);
                if (stats.rmwsSaved > beforeSaved) changed = true;
                run.clear();
            }
            rewritten.append(line);
            if (nl != std::string::npos) rewritten.push_back('\n');
        }
        pos = (nl == std::string::npos) ? code.size() : (nl + 1);
    }
    if (!run.empty()) {
        const std::size_t beforeSaved = stats.rmwsSaved;
        flushRun(run, rewritten, stats);
        if (stats.rmwsSaved > beforeSaved) changed = true;
        run.clear();
    }
    if (changed) code = std::move(rewritten);
    return stats;
}

RouteCoalesceStats coalesceLocalOrBytesInStatements(std::vector<emit::ModelStatement>& statements) {
    RouteCoalesceStats total;
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_ROUTE_COALESCE", true)) return total;
    if (statements.empty()) return total;

    // Pass 1: Coalesce multi-line runs within each individual statement.
    for (auto& st : statements) {
        total += coalesceLocalOrBytesInCode(st.code);
    }

    // Pass 2: Coalesce consecutive single-line Sync<false>::orByte statements across
    // adjacent ModelStatement entries (only when statements have no nested provenance sites).
    std::size_t i = 0;
    while (i < statements.size()) {
        if (!statements[i].sites.empty() ||
            statements[i].code.find(kLocalOrBytePrefix) == std::string::npos) {
            ++i;
            continue;
        }
        // Check if this statement consists exclusively of Sync<false>::orByte lines.
        auto allLocalOrLines = [](const std::string& s, std::vector<ParsedOrByte>& dst) -> bool {
            std::size_t p = 0;
            bool any = false;
            while (p < s.size()) {
                const std::size_t nl = s.find('\n', p);
                const std::size_t end = (nl == std::string::npos) ? s.size() : nl;
                const std::string_view ln(s.data() + p, end - p);
                if (!trimSpaces(ln).empty()) {
                    auto parsed = parseLocalOrByteLine(ln);
                    if (!parsed) return false;
                    dst.push_back(std::move(*parsed));
                    any = true;
                }
                p = (nl == std::string::npos) ? s.size() : (nl + 1);
            }
            return any;
        };

        std::vector<ParsedOrByte> run;
        if (!allLocalOrLines(statements[i].code, run)) {
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        while (j < statements.size() && statements[j].sites.empty()) {
            std::vector<ParsedOrByte> nextParsed;
            if (!allLocalOrLines(statements[j].code, nextParsed)) break;
            for (auto& p : nextParsed) run.push_back(std::move(p));
            ++j;
        }
        if (j > i + 1) {
            std::string merged;
            RouteCoalesceStats localStats;
            flushRun(run, merged, localStats);
            if (localStats.rmwsSaved > 0) {
                statements[i].code = std::move(merged);
                for (std::size_t k = i + 1; k < j; ++k) statements[k].code.clear();
                total += localStats;
            }
        }
        i = j;
    }
    return total;
}

} // namespace wolvrix::lib::transform::progsynth
