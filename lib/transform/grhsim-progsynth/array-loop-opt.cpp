#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"
#include "transform/grhsim-progsynth/p8-wave1.hpp"
#include "transform/grhsim-progsynth/p8-wave2.hpp"
#include "transform/grhsim-progsynth/p9-wave.hpp"
#include "transform/grhsim-progsynth/p10-wave.hpp"
#include "transform/grhsim-progsynth/p11-wave.hpp"
#include "transform/grhsim-progsynth/p12-wave.hpp"
#include "transform/grhsim-progsynth/p13-wave.hpp"
#include "transform/grhsim-progsynth/p15-wave.hpp"
#include "transform/grhsim-progsynth/p16-wave.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::progsynth {
namespace {

inline bool isIdentChar(char c) noexcept {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

std::string_view trim(std::string_view sv) noexcept {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return sv;
}

bool consumePrefix(std::string_view& sv, std::string_view p) noexcept {
    if (!sv.starts_with(p)) return false;
    sv.remove_prefix(p.size());
    return true;
}

bool consumeSuffix(std::string_view& sv, std::string_view s) noexcept {
    if (!sv.ends_with(s)) return false;
    sv.remove_suffix(s.size());
    return true;
}

std::string_view stripParens(std::string_view sv) noexcept {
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

std::string_view unwrapStaticCast(std::string_view sv) noexcept {
    sv = stripParens(sv);
    for (;;) {
        if (!sv.starts_with("static_cast<") || sv.back() != ')') break;
        const auto gt = sv.find(">(");
        if (gt == std::string_view::npos) break;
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
        sv = stripParens(sv.substr(gt + 2, sv.size() - gt - 3));
    }
    return sv;
}

std::optional<std::uint64_t> parseUintLiteral(std::string_view sv) noexcept {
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

std::vector<std::string_view> splitNonEmptyLines(std::string_view code) {
    std::vector<std::string_view> out;
    while (!code.empty()) {
        const auto nl = code.find('\n');
        const auto ln = trim(nl == std::string_view::npos ? code : code.substr(0, nl));
        code = (nl == std::string_view::npos) ? std::string_view{} : code.substr(nl + 1);
        if (!ln.empty()) out.push_back(ln);
    }
    return out;
}

int braceDelta(std::string_view s) noexcept {
    int d = 0;
    for (char c : s) {
        if (c == '{') ++d;
        else if (c == '}') --d;
    }
    return d;
}

struct IndexedRef {
    std::string prefix; // e.g. "grh_storage_0", "grh_state_79[19]", "grh_ps_rowor_0"
    std::size_t index = 0;
};

// Parse `<prefix>[<constUint>]` where `<prefix>` is either `<ident>` or `<ident>[<constUint>]`.
std::optional<IndexedRef> parseIndexedRef(std::string_view sv) {
    sv = unwrapStaticCast(sv);
    if (sv.empty() || sv.back() != ']') return std::nullopt;
    const auto lb = sv.rfind('[');
    if (lb == std::string_view::npos || lb == 0) return std::nullopt;
    const auto idxSv = sv.substr(lb + 1, sv.size() - lb - 2);
    const auto idxVal = parseUintLiteral(idxSv);
    if (!idxVal) return std::nullopt;
    const auto pfx = trim(sv.substr(0, lb));
    if (pfx.empty()) return std::nullopt;
    // Validate prefix is `ident`, `frame.ident`, or `ident[uint]` (no complex expressions).
    const auto lb2 = pfx.find('[');
    if (lb2 == std::string_view::npos) {
        const auto dot = pfx.find('.');
        if (dot == std::string_view::npos) {
            for (char c : pfx) if (!isIdentChar(c)) return std::nullopt;
        } else {
            const auto lhs = pfx.substr(0, dot);
            const auto rhs = pfx.substr(dot + 1);
            if (lhs != "frame" || rhs.empty()) return std::nullopt;
            for (char c : rhs) if (!isIdentChar(c)) return std::nullopt;
        }
    } else {
        if (pfx.back() != ']') return std::nullopt;
        const auto baseName = pfx.substr(0, lb2);
        if (baseName.empty()) return std::nullopt;
        for (char c : baseName) if (!isIdentChar(c)) return std::nullopt;
        if (!parseUintLiteral(pfx.substr(lb2 + 1, pfx.size() - lb2 - 2))) return std::nullopt;
    }
    return IndexedRef{std::string(pfx), static_cast<std::size_t>(*idxVal)};
}

bool isValidIdent(std::string_view sv) noexcept {
    if (sv.empty() || !(std::isalpha(static_cast<unsigned char>(sv.front())) || sv.front() == '_'))
        return false;
    for (char c : sv) if (!isIdentChar(c)) return false;
    return true;
}

// Parse `std::uint{8,16,32,64}_t <name>{};` or `... = 0;`
std::optional<std::string> parseSimpleDeclLine(std::string_view sv) {
    sv = trim(sv);
    for (std::string_view ty : {"std::uint8_t ", "std::uint16_t ", "std::uint32_t ", "std::uint64_t "}) {
        if (sv.starts_with(ty)) {
            sv.remove_prefix(ty.size());
            if (sv.ends_with("{};")) {
                sv.remove_suffix(3);
                sv = trim(sv);
                if (isValidIdent(sv)) return std::string(sv);
            } else if (sv.ends_with(" = 0;")) {
                sv.remove_suffix(5);
                sv = trim(sv);
                if (isValidIdent(sv)) return std::string(sv);
            }
        }
    }
    return std::nullopt;
}

bool isDeclOnlyStatement(std::string_view code) {
    const auto lines = splitNonEmptyLines(code);
    if (lines.empty()) return false;
    for (const auto ln : lines) {
        if (!parseSimpleDeclLine(ln)) return false;
    }
    return true;
}

void stripDeadDeclLines(std::vector<emit::ModelStatement>& stmts,
                        const std::unordered_set<std::string>& deadDecls)
{
    if (deadDecls.empty()) return;
    for (auto& st : stmts) {
        if (st.code.find("grh_l_") == std::string::npos) continue;
        // Allow bundled decl statements that may also include `_BitInt` or `std::array` decls.
        const auto lines = splitNonEmptyLines(st.code);
        bool allDecls = !lines.empty();
        for (const auto ln : lines) {
            if (parseSimpleDeclLine(ln)) continue;
            if ((ln.starts_with("unsigned _BitInt(") || ln.starts_with("std::array<")) &&
                (ln.ends_with("{};") || ln.ends_with(" = 0;")))
                continue;
            allDecls = false;
            break;
        }
        if (!allDecls) continue;
        std::string kept;
        bool removedAny = false;
        for (const auto ln : lines) {
            if (auto d = parseSimpleDeclLine(ln); d && deadDecls.contains(*d)) {
                removedAny = true;
                continue;
            }
            kept.append(ln);
            kept.push_back('\n');
        }
        if (removedAny) {
            st.code = std::move(kept);
            if (st.code.empty()) st.origin.reset();
        }
    }
}

// Count exact identifier occurrences across all statements, and track first/last statement index.
struct IdentStats {
    std::size_t count = 0;
    std::size_t firstStmt = SIZE_MAX;
    std::size_t lastStmt = 0;
};

std::unordered_map<std::string, IdentStats> buildIdentStats(
    const std::vector<emit::ModelStatement>& stmts)
{
    std::unordered_map<std::string, IdentStats> map;
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        const std::string& s = stmts[i].code;
        std::size_t p = 0;
        while (p < s.size()) {
            // Only index `grh_l_` identifiers (keeps map tiny & fast!).
            const auto pos = s.find("grh_l_", p);
            if (pos == std::string::npos) break;
            if (pos > 0 && isIdentChar(s[pos - 1])) { p = pos + 6; continue; }
            std::size_t end = pos + 6;
            while (end < s.size() && isIdentChar(s[end])) ++end;
            auto& st = map[s.substr(pos, end - pos)];
            ++st.count;
            if (st.firstStmt == SIZE_MAX) st.firstStmt = i;
            st.lastStmt = i;
            p = end;
        }
    }
    return map;
}

void replaceIdentsInStatements(
    std::vector<emit::ModelStatement>& stmts,
    const std::unordered_map<std::string, std::string>& replacements,
    std::size_t startIdx)
{
    if (replacements.empty()) return;
    for (std::size_t i = startIdx; i < stmts.size(); ++i) {
        std::string& s = stmts[i].code;
        if (s.find("grh_l_") == std::string::npos) continue;
        std::string out;
        std::size_t last = 0;
        std::size_t p = 0;
        bool changed = false;
        while (p < s.size()) {
            const auto pos = s.find("grh_l_", p);
            if (pos == std::string::npos) break;
            if (pos > 0 && isIdentChar(s[pos - 1])) { p = pos + 6; continue; }
            std::size_t end = pos + 6;
            while (end < s.size() && isIdentChar(s[end])) ++end;
            const std::string key = s.substr(pos, end - pos);
            if (const auto it = replacements.find(key); it != replacements.end()) {
                if (!changed) {
                    out.reserve(s.size() + 64);
                    changed = true;
                }
                out.append(s, last, pos - last);
                out.append(it->second);
                last = end;
            }
            p = end;
        }
        if (changed) {
            out.append(s, last, s.size() - last);
            s = std::move(out);
        }
    }
}

std::shared_ptr<const emit::CppOrigin> mergeOrigins(
    const std::vector<emit::ModelStatement>& stmts, std::size_t first, std::size_t last)
{
    std::shared_ptr<const emit::CppOrigin> base;
    std::vector<core::OperationId> extra;
    for (std::size_t i = first; i <= last && i < stmts.size(); ++i) {
        const auto& org = stmts[i].origin;
        if (!org) continue;
        if (!base) {
            base = org;
        } else {
            if (org->operation) extra.push_back(org->operation);
            extra.insert(extra.end(), org->additionalOperations.begin(), org->additionalOperations.end());
        }
    }
    if (!base || extra.empty()) return base;
    auto merged = std::make_shared<emit::CppOrigin>(*base);
    merged->additionalOperations.insert(merged->additionalOperations.end(), extra.begin(), extra.end());
    return merged;
}

std::size_t nextNonEmptyStmt(const std::vector<emit::ModelStatement>& stmts, std::size_t pos) noexcept {
    while (pos < stmts.size() && trim(stmts[pos].code).empty()) ++pos;
    return pos;
}

std::vector<int> computeStatementEntryDepths(const std::vector<emit::ModelStatement>& stmts) {
    std::vector<int> depths(stmts.size(), 0);
    int d = 0;
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        depths[i] = d;
        d += braceDelta(stmts[i].code);
    }
    return depths;
}

// =============================================================================
// Transform A: Contiguous Row-OR Matrix (`grh_progsynth_row_or_u8`)
// Matches `M >= 8` adjacent blocks:
//   {
//     std::uint{16,32,64}_t grh_c_assembly_X = 0;
//     grh_c_assembly_X |= static_cast<...>(grh_storage_0[s_k]) << k;   (k = 0..K-1, K >= 4)
//     grh_l_A = static_cast<...>(((grh_c_assembly_X) & mask));         (mask == (1<<K)-1)
//   }
//   grh_l_B = static_cast<std::uint8_t>((grh_l_A != 0));
//   [optional: grh_l_C = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[m]) & static_cast<std::uint32_t>(grh_l_B)));]
// =============================================================================
struct RowOrEntry {
    std::size_t firstStmt = 0;
    std::size_t lastStmt = 0;
    std::string srcPrefix;
    std::vector<std::size_t> srcIndices;
    std::string maskPrefix;
    std::optional<std::size_t> maskIndex;
    std::string varA;
    std::string varB;
    std::string varOut; // varC if masked, else varB
};

std::optional<RowOrEntry> parseRowOrEntry(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    const std::unordered_map<std::string, IdentStats>& idStats,
    std::size_t startIdx)
{
    if (startIdx >= stmts.size() || depths[startIdx] != 0) return std::nullopt;
    const auto& s0 = stmts[startIdx].code;
    if (s0.find("grh_c_assembly_") == std::string::npos || s0.find("grh_storage_") == std::string::npos)
        return std::nullopt;

    const auto lines = splitNonEmptyLines(s0);
    if (lines.size() < 8 || lines.front() != "{" || lines.back() != "}") return std::nullopt;

    // Line 1: `std::uint{16,32,64}_t <asmName> = 0;`
    std::string_view l1 = lines[1];
    std::string asmName;
    for (std::string_view ty : {"std::uint16_t ", "std::uint32_t ", "std::uint64_t "}) {
        if (l1.starts_with(ty) && l1.ends_with(" = 0;")) {
            l1.remove_prefix(ty.size());
            l1.remove_suffix(5);
            asmName = std::string(trim(l1));
            break;
        }
    }
    if (asmName.empty() || !asmName.starts_with("grh_c_assembly_")) return std::nullopt;

    // Lines 2 .. lines.size()-3: `<asmName> |= static_cast<...>(<grh_storage_N>[<idx>]) << <bit>;`
    const std::size_t kCount = lines.size() - 4;
    if (kCount < 4 || kCount > 63) return std::nullopt;
    std::string srcPrefix;
    std::vector<std::size_t> srcIndices;
    srcIndices.reserve(kCount);
    for (std::size_t k = 0; k < kCount; ++k) {
        auto ln = lines[2 + k];
        if (!consumePrefix(ln, asmName) || !consumePrefix(ln, " |= ") || !consumeSuffix(ln, ";"))
            return std::nullopt;
        const auto shPos = ln.rfind(" << ");
        if (shPos == std::string_view::npos) return std::nullopt;
        const auto shiftVal = parseUintLiteral(ln.substr(shPos + 4));
        if (!shiftVal || *shiftVal != k) return std::nullopt;
        const auto ref = parseIndexedRef(ln.substr(0, shPos));
        if (!ref || !ref->prefix.starts_with("grh_storage_")) return std::nullopt;
        if (k == 0) srcPrefix = ref->prefix;
        else if (ref->prefix != srcPrefix) return std::nullopt;
        srcIndices.push_back(ref->index);
    }

    // Line lines.size()-2: `<varA> = static_cast<...>(((<asmName>) & <mask>));`
    auto lLast = lines[lines.size() - 2];
    const auto eqA = lLast.find(" = ");
    if (eqA == std::string_view::npos || !consumeSuffix(lLast, ";")) return std::nullopt;
    const std::string varA(trim(lLast.substr(0, eqA)));
    if (!varA.starts_with("grh_l_")) return std::nullopt;
    auto rhsA = unwrapStaticCast(lLast.substr(eqA + 3));
    const auto ampPos = rhsA.rfind(" & ");
    if (ampPos == std::string_view::npos) return std::nullopt;
    if (stripParens(rhsA.substr(0, ampPos)) != asmName) return std::nullopt;
    const auto maskVal = parseUintLiteral(rhsA.substr(ampPos + 3));
    const std::uint64_t expectedMask = (std::uint64_t{1} << kCount) - 1ULL;
    if (!maskVal || *maskVal != expectedMask) return std::nullopt;

    // Next non-empty statement: `<varB> = static_cast<std::uint8_t>((<varA> != 0));`
    const std::size_t idxB = nextNonEmptyStmt(stmts, startIdx + 1);
    if (idxB >= stmts.size() || depths[idxB] != 0) return std::nullopt;
    const auto linesB = splitNonEmptyLines(stmts[idxB].code);
    if (linesB.size() != 1) return std::nullopt;
    auto lnB = linesB[0];
    const auto eqB = lnB.find(" = ");
    if (eqB == std::string_view::npos || !consumeSuffix(lnB, ";")) return std::nullopt;
    const std::string varB(trim(lnB.substr(0, eqB)));
    if (!varB.starts_with("grh_l_")) return std::nullopt;
    auto rhsB = unwrapStaticCast(lnB.substr(eqB + 3));
    if (!consumeSuffix(rhsB, " != 0") || stripParens(rhsB) != varA) return std::nullopt;

    // Verify `varA` is ONLY declared + defined here + used in `idxB` (count <= 3: decl + def + use).
    const auto itA = idStats.find(varA);
    if (itA == idStats.end() || itA->second.count > 3 || itA->second.lastStmt != idxB)
        return std::nullopt;

    RowOrEntry entry;
    entry.firstStmt = startIdx;
    entry.lastStmt = idxB;
    entry.srcPrefix = std::move(srcPrefix);
    entry.srcIndices = std::move(srcIndices);
    entry.varA = varA;
    entry.varB = varB;
    entry.varOut = varB;

    // Optional next statement: `<varC> = static_cast<std::uint8_t>((...grh_storage_N[m]... & ...<varB>...));`
    const std::size_t idxC = nextNonEmptyStmt(stmts, idxB + 1);
    if (idxC < stmts.size() && depths[idxC] == 0) {
        const auto linesC = splitNonEmptyLines(stmts[idxC].code);
        if (linesC.size() == 1) {
            auto lnC = linesC[0];
            const auto eqC = lnC.find(" = ");
            if (eqC != std::string_view::npos && consumeSuffix(lnC, ";")) {
                const std::string varC(trim(lnC.substr(0, eqC)));
                auto rhsC = unwrapStaticCast(lnC.substr(eqC + 3));
                const auto ampC = rhsC.find(" & ");
                if (varC.starts_with("grh_l_") && ampC != std::string_view::npos) {
                    const auto lhsC = unwrapStaticCast(rhsC.substr(0, ampC));
                    const auto rhsC2 = unwrapStaticCast(rhsC.substr(ampC + 3));
                    std::optional<IndexedRef> mRef;
                    if (rhsC2 == varB) mRef = parseIndexedRef(lhsC);
                    else if (lhsC == varB) mRef = parseIndexedRef(rhsC2);
                    if (mRef && mRef->prefix.starts_with("grh_storage_")) {
                        const auto itB = idStats.find(varB);
                        if (itB != idStats.end() && itB->second.count <= 3 && itB->second.lastStmt == idxC) {
                            entry.maskPrefix = mRef->prefix;
                            entry.maskIndex = mRef->index;
                            entry.varOut = varC;
                            entry.lastStmt = idxC;
                        }
                    }
                }
            }
        }
    }

    // Verify `varOut` has no uses before `entry.lastStmt` (other than its declaration!).
    const auto itOut = idStats.find(entry.varOut);
    if (itOut == idStats.end()) return std::nullopt;
    // Check that `varOut` is never assigned anywhere else in the function (quick scan).
    const std::string assignPat = entry.varOut + " = ";
    for (std::size_t j = 0; j < stmts.size(); ++j) {
        if (j == entry.lastStmt) continue;
        if (stmts[j].code.find(assignPat) != std::string::npos) return std::nullopt;
        if (j < entry.firstStmt && stmts[j].code.find(entry.varOut) != std::string::npos) {
            if (!isDeclOnlyStatement(stmts[j].code)) return std::nullopt;
        }
    }

    return entry;
}

bool runRowOrPass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats, std::size_t& uid) {
    const auto depths = computeStatementEntryDepths(stmts);
    const auto idStats = buildIdentStats(stmts);

    bool anyChanged = false;
    std::unordered_set<std::string> deadDecls;
    std::unordered_map<std::string, std::string> rewrites;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto first = parseRowOrEntry(stmts, depths, idStats, i);
        if (!first) { ++i; continue; }

        std::vector<RowOrEntry> run;
        run.push_back(std::move(*first));
        std::vector<std::size_t> strides; // per-source stride in {1, 2}
        std::size_t cur = nextNonEmptyStmt(stmts, run.back().lastStmt + 1);
        while (cur < stmts.size()) {
            auto nxt = parseRowOrEntry(stmts, depths, idStats, cur);
            if (!nxt) break;
            const auto& prev = run.back();
            if (nxt->srcPrefix != prev.srcPrefix ||
                nxt->srcIndices.size() != prev.srcIndices.size() ||
                nxt->maskIndex.has_value() != prev.maskIndex.has_value())
                break;
            if (prev.maskIndex && (nxt->maskPrefix != prev.maskPrefix || *nxt->maskIndex != *prev.maskIndex + 1U)) break;
            bool contig = true;
            if (strides.empty()) {
                strides.resize(prev.srcIndices.size(), 1U);
                for (std::size_t k = 0; k < prev.srcIndices.size(); ++k) {
                    const std::size_t d = (nxt->srcIndices[k] >= prev.srcIndices[k])
                        ? (nxt->srcIndices[k] - prev.srcIndices[k]) : 0U;
                    if (d != 1U && d != 2U) { contig = false; break; }
                    strides[k] = d;
                }
            } else {
                for (std::size_t k = 0; k < prev.srcIndices.size(); ++k) {
                    if (nxt->srcIndices[k] != prev.srcIndices[k] + strides[k]) { contig = false; break; }
                }
            }
            if (!contig) break;
            run.push_back(std::move(*nxt));
            cur = nextNonEmptyStmt(stmts, run.back().lastStmt + 1);
        }

        if (run.size() < 8) {
            i = run.back().lastStmt + 1;
            continue;
        }

        // Partition sources into stride-1 (`srcs1`) and stride-2 (`srcs2`)!
        std::vector<std::size_t> s1Bases, s2Bases;
        for (std::size_t k = 0; k < run.front().srcIndices.size(); ++k) {
            if (strides[k] == 1U) s1Bases.push_back(run.front().srcIndices[k]);
            else s2Bases.push_back(run.front().srcIndices[k]);
        }

        // Emit ONE call to `grh_progsynth_row_or_u8` for the entire contiguous run!
        const std::string arrName = "grh_ps_rowor_" + std::to_string(uid++);
        const std::size_t M = run.size();
        std::string code;
        code.reserve(160 + (s1Bases.size() + s2Bases.size()) * 28);
        code += "alignas(64) std::uint8_t " + arrName + "[" + std::to_string(M) + "];\n{\n";
        std::string s1Arg = "nullptr";
        if (!s1Bases.empty()) {
            code += "const std::uint8_t* const grh_ps_s1[" + std::to_string(s1Bases.size()) + "] = {";
            for (std::size_t k = 0; k < s1Bases.size(); ++k) {
                if (k) code += ", ";
                code += "&" + run.front().srcPrefix + "[" + std::to_string(s1Bases[k]) + "]";
            }
            code += "};\n";
            s1Arg = "grh_ps_s1";
        }
        std::string s2Arg = "nullptr";
        if (!s2Bases.empty()) {
            code += "const std::uint8_t* const grh_ps_s2[" + std::to_string(s2Bases.size()) + "] = {";
            for (std::size_t k = 0; k < s2Bases.size(); ++k) {
                if (k) code += ", ";
                code += "&" + run.front().srcPrefix + "[" + std::to_string(s2Bases[k]) + "]";
            }
            code += "};\n";
            s2Arg = "grh_ps_s2";
        }
        const std::string maskArg = run.front().maskIndex
            ? ("&" + run.front().maskPrefix + "[" + std::to_string(*run.front().maskIndex) + "]")
            : "nullptr";
        code += "grh_progsynth_row_or_u8(" + s1Arg + ", " + std::to_string(s1Bases.size()) + "U, " +
                s2Arg + ", " + std::to_string(s2Bases.size()) + "U, " + maskArg +
                ", " + arrName + ", " + std::to_string(M) + "U);\n}\n";

        const std::size_t firstPos = run.front().firstStmt;
        const std::size_t lastPos = run.back().lastStmt;
        auto merged = mergeOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
            stmts[j].code.clear();
            stmts[j].origin.reset();
        }
        for (std::size_t r = 0; r < M; ++r) {
            deadDecls.insert(run[r].varA);
            deadDecls.insert(run[r].varB);
            deadDecls.insert(run[r].varOut);
            rewrites[run[r].varOut] = arrName + "[" + std::to_string(r) + "]";
        }
        ++stats.rowOrRuns;
        stats.rowOrRows += M;
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        // Erase dead declarations and rewrite downstream uses of replaced outputs.
        stripDeadDeclLines(stmts, deadDecls);
        replaceIdentsInStatements(stmts, rewrites, 0);
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// Transform B0: Contiguous `std::uint8_t` State Snapshot Coalescing (`memcpy`)
// Coalesces `N >= 16` adjacent `grh_l_X = static_cast<std::uint8_t>(grh_state_S[slot][base+i]);`
// into `std::uint8_t grh_ps_snap_K[N]; std::memcpy(...)`, enabling Transform B2!
// =============================================================================
struct StateReadEntry {
    std::size_t stmtIdx = 0;
    std::string varName;
    std::string statePrefix;
    std::size_t index = 0;
};

std::optional<StateReadEntry> parseU8StateRead(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    std::size_t idx)
{
    if (idx >= stmts.size() || depths[idx] != 0) return std::nullopt;
    const auto lines = splitNonEmptyLines(stmts[idx].code);
    if (lines.size() != 1) return std::nullopt;
    auto ln = lines[0];
    if (!ln.starts_with("grh_l_") || !consumeSuffix(ln, ";")) return std::nullopt;
    constexpr std::string_view kCastPrefix = " = static_cast<std::uint8_t>(";
    const auto eq = ln.find(kCastPrefix);
    if (eq == std::string_view::npos || !ln.ends_with(")")) return std::nullopt;
    const std::string varName(trim(ln.substr(0, eq)));
    if (!isValidIdent(varName)) return std::nullopt;
    auto rhs = ln.substr(eq + kCastPrefix.size(), ln.size() - eq - kCastPrefix.size() - 1U);
    const auto ref = parseIndexedRef(rhs);
    if (!ref || !ref->prefix.starts_with("grh_state_")) return std::nullopt;
    return StateReadEntry{idx, varName, ref->prefix, ref->index};
}

bool runStateSnapshotPass(std::vector<emit::ModelStatement>& stmts, std::size_t& uid) {
    const auto depths = computeStatementEntryDepths(stmts);
    const auto idStats = buildIdentStats(stmts);

    bool anyChanged = false;
    std::unordered_set<std::string> deadDecls;
    std::unordered_map<std::string, std::string> rewrites;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto first = parseU8StateRead(stmts, depths, i);
        if (!first) { ++i; continue; }

        std::vector<StateReadEntry> run;
        run.push_back(std::move(*first));
        std::size_t cur = nextNonEmptyStmt(stmts, i + 1);
        while (cur < stmts.size()) {
            auto nxt = parseU8StateRead(stmts, depths, cur);
            if (!nxt || nxt->statePrefix != run.back().statePrefix || nxt->index != run.back().index + 1U)
                break;
            run.push_back(std::move(*nxt));
            cur = nextNonEmptyStmt(stmts, cur + 1);
        }

        if (run.size() < 16) {
            i = run.back().stmtIdx + 1;
            continue;
        }

        // Verify every variable in `run` is single-assignment and never used before `run.front().stmtIdx`.
        bool safe = true;
        std::unordered_set<std::string> runVars;
        for (const auto& e : run) {
            if (!runVars.insert(e.varName).second) { safe = false; break; }
            const auto it = idStats.find(e.varName);
            if (it == idStats.end()) { safe = false; break; }
        }
        if (safe) {
            const std::size_t firstPos = run.front().stmtIdx;
            const std::size_t lastPos = run.back().stmtIdx;
            for (std::size_t j = 0; j < stmts.size() && safe; ++j) {
                if (j >= firstPos && j <= lastPos) continue;
                const std::string& s = stmts[j].code;
                if (s.find("grh_l_") == std::string::npos) continue;
                if (isDeclOnlyStatement(s)) continue;
                // Check if any runVar appears before firstPos or as LHS of `=`.
                std::size_t p = 0;
                while (p < s.size()) {
                    const auto pos = s.find("grh_l_", p);
                    if (pos == std::string::npos) break;
                    if (pos > 0 && isIdentChar(s[pos - 1])) { p = pos + 6; continue; }
                    std::size_t end = pos + 6;
                    while (end < s.size() && isIdentChar(s[end])) ++end;
                    if (runVars.contains(s.substr(pos, end - pos))) {
                        if (j < firstPos) { safe = false; break; }
                        // Reject if mutated (`var =` or `var |=` etc.).
                        std::size_t q = end;
                        while (q < s.size() && s[q] == ' ') ++q;
                        if (q < s.size() && s[q] == '=' && (q + 1 >= s.size() || s[q + 1] != '=')) {
                            safe = false; break;
                        }
                    }
                    p = end;
                }
            }
        }

        if (!safe) {
            i = run.back().stmtIdx + 1;
            continue;
        }

        const std::string arrName = "grh_ps_snap_" + std::to_string(uid++);
        const std::size_t N = run.size();
        std::string code = "alignas(64) std::uint8_t " + arrName + "[" + std::to_string(N) + "];\n"
            "grh_progsynth_snap_u8(" + arrName + ", &" + run.front().statePrefix + "[" +
            std::to_string(run.front().index) + "], " + std::to_string(N) + "U);\n";

        const std::size_t firstPos = run.front().stmtIdx;
        const std::size_t lastPos = run.back().stmtIdx;
        auto merged = mergeOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
            stmts[j].code.clear();
            stmts[j].origin.reset();
        }
        for (std::size_t r = 0; r < N; ++r) {
            deadDecls.insert(run[r].varName);
            rewrites[run[r].varName] = arrName + "[" + std::to_string(r) + "]";
        }
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        stripDeadDeclLines(stmts, deadDecls);
        replaceIdentsInStatements(stmts, rewrites, 0);
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// Helper: emit change-flag accumulation for a `<= 64`-entry call returning `std::uint64_t chgMask`.
std::string emitChgMaskUpdate(
    const std::string& callExpr,
    const std::vector<std::string>& chgVars,
    std::size_t offset,
    std::size_t count)
{
    std::map<std::string, std::uint64_t> masks;
    for (std::size_t j = 0; j < count; ++j) {
        masks[chgVars[offset + j]] |= (std::uint64_t{1} << j);
    }
    if (masks.size() == 1) {
        return masks.begin()->first + " |= static_cast<std::uint8_t>(" + callExpr + " != 0ULL);\n";
    }
    std::string out = "{\nconst std::uint64_t grh_ps_cm = " + callExpr + ";\n";
    out += "if (grh_ps_cm) {\n";
    for (const auto& [var, m] : masks) {
        out += "    " + var + " |= static_cast<std::uint8_t>((grh_ps_cm & " + std::to_string(m) + "ULL) != 0ULL);\n";
    }
    out += "}\n}\n";
    return out;
}

enum class ElemType { U8, U16, U32, U64 };

std::optional<ElemType> parseElemType(std::string_view ty) noexcept {
    if (ty == "std::uint8_t") return ElemType::U8;
    if (ty == "std::uint16_t") return ElemType::U16;
    if (ty == "std::uint32_t") return ElemType::U32;
    if (ty == "std::uint64_t") return ElemType::U64;
    return std::nullopt;
}

const char* elemSuffix(ElemType t) noexcept {
    switch (t) {
    case ElemType::U8: return "u8";
    case ElemType::U16: return "u16";
    case ElemType::U32: return "u32";
    case ElemType::U64: return "u64";
    }
    return "u8";
}

std::uint64_t fullMaskForType(ElemType t) noexcept {
    switch (t) {
    case ElemType::U8: return 0xFFULL;
    case ElemType::U16: return 0xFFFFULL;
    case ElemType::U32: return 0xFFFFFFFFULL;
    case ElemType::U64: return ~std::uint64_t{0};
    }
    return 0xFFULL;
}

std::string maskLiteralForType(ElemType t, std::uint64_t m) {
    switch (t) {
    case ElemType::U8: return "static_cast<std::uint8_t>(" + std::to_string(m & 0xFFULL) + "U)";
    case ElemType::U16: return "static_cast<std::uint16_t>(" + std::to_string(m & 0xFFFFULL) + "U)";
    case ElemType::U32: return "static_cast<std::uint32_t>(" + std::to_string(m & 0xFFFFFFFFULL) + "U)";
    case ElemType::U64: return std::to_string(m) + "ULL";
    }
    return "0U";
}

// =============================================================================
// Transform B1: Contiguous Branchless Masked State-Array Write
//   {
//     const bool grh_en = static_cast<bool>((<enArr>[<enIdx>] != 0));
//     auto& cell = <statePrefix>[<dstIdx>];
//     const auto grh_val = static_cast<T>(<0x0ULL | valArr[valIdx] (& mask)>);
//     const auto next = static_cast<T>(__builtin_unpredictable(grh_en) ? grh_val : cell);
//     <chgVar> |= static_cast<std::uint8_t>(next != cell);
//     cell = next;
//   }
// =============================================================================
struct MaskedWriteEntry {
    std::size_t stmtIdx = 0;
    ElemType elemType = ElemType::U8;
    std::string enPrefix;
    std::size_t enIndex = 0;
    std::string dstPrefix;
    std::size_t dstIndex = 0;
    bool isZero = false;
    std::string valPrefix;
    std::size_t valIndex = 0;
    std::uint64_t valMask = 0;
    std::string chgVar;
};

// Parse `<expr>` into either zero OR `(valArr[idx], mask)`.
bool parseValExpr(std::string_view sv, ElemType et, bool& isZero, std::string& valPrefix,
                  std::size_t& valIndex, std::uint64_t& valMask)
{
    sv = unwrapStaticCast(sv);
    if (auto lit = parseUintLiteral(sv); lit && *lit == 0ULL) {
        isZero = true;
        valMask = 0;
        return true;
    }
    isZero = false;
    valMask = fullMaskForType(et);
    const auto amp = sv.rfind(" & ");
    if (amp != std::string_view::npos) {
        const auto m = parseUintLiteral(sv.substr(amp + 3));
        if (!m) return false;
        valMask = *m & fullMaskForType(et);
        sv = unwrapStaticCast(sv.substr(0, amp));
    }
    const auto ref = parseIndexedRef(sv);
    if (!ref || !ref->prefix.starts_with("grh_storage_")) return false;
    valPrefix = ref->prefix;
    valIndex = ref->index;
    return true;
}

std::optional<MaskedWriteEntry> parseMaskedWrite(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    std::size_t idx)
{
    if (idx >= stmts.size() || depths[idx] != 0) return std::nullopt;
    const auto& s = stmts[idx].code;
    if (s.find("__builtin_unpredictable(grh_en) ? grh_val : cell") == std::string::npos)
        return std::nullopt;
    const auto lines = splitNonEmptyLines(s);
    if (lines.size() != 8 || lines[0] != "{" || lines[7] != "}") return std::nullopt;

    // L1: const bool grh_en = static_cast<bool>((<enRef> != 0));
    auto l1 = lines[1];
    if (!consumePrefix(l1, "const bool grh_en = static_cast<bool>((") || !consumeSuffix(l1, " != 0));"))
        return std::nullopt;
    const auto enRef = parseIndexedRef(l1);
    if (!enRef || !(enRef->prefix.starts_with("grh_storage_") || enRef->prefix.starts_with("grh_ps_rowor_")))
        return std::nullopt;

    // L2: auto& cell = <stateRef>;
    auto l2 = lines[2];
    if (!consumePrefix(l2, "auto& cell = ") || !consumeSuffix(l2, ";")) return std::nullopt;
    const auto dstRef = parseIndexedRef(l2);
    if (!dstRef || !dstRef->prefix.starts_with("grh_state_")) return std::nullopt;

    // L4: const auto next = static_cast<T>(__builtin_unpredictable(grh_en) ? grh_val : cell);
    auto l4 = lines[4];
    if (!consumePrefix(l4, "const auto next = static_cast<")) return std::nullopt;
    const auto gt4 = l4.find(">(");
    if (gt4 == std::string_view::npos) return std::nullopt;
    const auto etOpt = parseElemType(l4.substr(0, gt4));
    if (!etOpt) return std::nullopt;
    if (l4.substr(gt4 + 2) != "__builtin_unpredictable(grh_en) ? grh_val : cell);") return std::nullopt;

    // L3: const auto grh_val = static_cast<T>(...);
    auto l3 = lines[3];
    if (!consumePrefix(l3, "const auto grh_val = ") || !consumeSuffix(l3, ";")) return std::nullopt;
    MaskedWriteEntry e;
    e.stmtIdx = idx;
    e.elemType = *etOpt;
    e.enPrefix = enRef->prefix;
    e.enIndex = enRef->index;
    e.dstPrefix = dstRef->prefix;
    e.dstIndex = dstRef->index;
    if (!parseValExpr(l3, *etOpt, e.isZero, e.valPrefix, e.valIndex, e.valMask)) return std::nullopt;

    // L5: <chgVar> |= static_cast<std::uint8_t>(next != cell);
    auto l5 = lines[5];
    const auto orPos = l5.find(" |= static_cast<std::uint8_t>(next != cell);");
    if (orPos == std::string_view::npos) return std::nullopt;
    const auto chgVar = trim(l5.substr(0, orPos));
    if (!isValidIdent(chgVar)) return std::nullopt;
    e.chgVar = std::string(chgVar);

    // L6: cell = next;
    if (lines[6] != "cell = next;") return std::nullopt;

    return e;
}

bool runMaskedWritePass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    const auto depths = computeStatementEntryDepths(stmts);
    bool anyChanged = false;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto first = parseMaskedWrite(stmts, depths, i);
        if (!first) { ++i; continue; }

        // Gather maximal run where enIndex += 1, dstIndex += 1, same elemType, same isZero, same valPrefix, same valMask.
        // Determine value-index mode: Zero, Contig (+1), or Mod8 (`valBase + (r & 7)` for u8!).
        std::vector<MaskedWriteEntry> run;
        run.push_back(std::move(*first));
        enum class ValMode { Zero, Unknown, Contig, Mod8 };
        ValMode mode = run.front().isZero ? ValMode::Zero : ValMode::Unknown;

        std::size_t cur = nextNonEmptyStmt(stmts, i + 1);
        while (cur < stmts.size()) {
            auto nxt = parseMaskedWrite(stmts, depths, cur);
            if (!nxt) break;
            const auto& prev = run.back();
            if (nxt->elemType != prev.elemType ||
                nxt->enPrefix != prev.enPrefix || nxt->enIndex != prev.enIndex + 1U ||
                nxt->dstPrefix != prev.dstPrefix || nxt->dstIndex != prev.dstIndex + 1U ||
                nxt->isZero != prev.isZero ||
                nxt->valPrefix != prev.valPrefix || nxt->valMask != prev.valMask)
                break;

            if (!nxt->isZero) {
                const std::size_t r = run.size();
                const std::size_t base = run.front().valIndex;
                if (mode == ValMode::Unknown) {
                    if (nxt->valIndex == base + r) {
                        // Still could be either Contig or Mod8 if r < 8!
                    } else if (r == 8 && nxt->elemType == ElemType::U8 && nxt->valIndex == base) {
                        mode = ValMode::Mod8;
                    } else {
                        break;
                    }
                } else if (mode == ValMode::Contig) {
                    if (nxt->valIndex != base + r) break;
                } else if (mode == ValMode::Mod8) {
                    if (nxt->valIndex != base + (r & 7U)) break;
                }
            }
            run.push_back(std::move(*nxt));
            cur = nextNonEmptyStmt(stmts, cur + 1);
        }

        if (run.size() < 8) {
            i = run.back().stmtIdx + 1;
            continue;
        }
        if (mode == ValMode::Unknown) {
            // Check all indices strictly base + r -> Contig!
            bool isContig = true;
            for (std::size_t r = 0; r < run.size(); ++r) {
                if (run[r].valIndex != run.front().valIndex + r) { isContig = false; break; }
            }
            if (!isContig) {
                i = run.back().stmtIdx + 1;
                continue;
            }
            mode = ValMode::Contig;
        }
        // Double-check Mod8 strictly covers all 8 bytes `base..base+7` and matches `base + (r & 7)`.
        if (mode == ValMode::Mod8) {
            bool ok = (run.size() >= 8 && run.front().elemType == ElemType::U8);
            for (std::size_t r = 0; r < run.size() && ok; ++r) {
                if (run[r].valIndex != run.front().valIndex + (r & 7U)) ok = false;
            }
            if (!ok) {
                i = run.back().stmtIdx + 1;
                continue;
            }
        }

        std::vector<std::string> chgVars;
        chgVars.reserve(run.size());
        for (const auto& e : run) chgVars.push_back(e.chgVar);

        std::string code;
        const std::size_t N = run.size();
        const ElemType et = run.front().elemType;
        const char* sfx = elemSuffix(et);
        for (std::size_t off = 0; off < N; off += 64U) {
            const std::size_t cnt = std::min<std::size_t>(64U, N - off);
            const std::string dstArg = "&" + run[off].dstPrefix + "[" + std::to_string(run[off].dstIndex) + "]";
            const std::string enArg = "&" + run[off].enPrefix + "[" + std::to_string(run[off].enIndex) + "]";
            std::string call;
            if (mode == ValMode::Zero) {
                call = "grh_progsynth_masked_zero_" + std::string(sfx) + "(" + dstArg + ", " + enArg +
                       ", " + std::to_string(cnt) + "U)";
            } else if (mode == ValMode::Contig) {
                const std::string valArg = "&" + run[off].valPrefix + "[" + std::to_string(run[off].valIndex) + "]";
                call = "grh_progsynth_masked_copy(" + dstArg + ", " + enArg + ", " +
                       valArg + ", " + std::to_string(run.front().valMask) + "ULL, " + std::to_string(cnt) + "U)";
            } else {
                // Mod8: note `off` is a multiple of 64 (hence multiple of 8!), so `(off + j) & 7 == j & 7`!
                const std::string valArg = "&" + run.front().valPrefix + "[" + std::to_string(run.front().valIndex) + "]";
                call = "grh_progsynth_masked_copy_mod8_u8(" + dstArg + ", " + enArg + ", " + valArg + ", " +
                       maskLiteralForType(ElemType::U8, run.front().valMask) + ", " + std::to_string(cnt) + "U)";
            }
            code += emitChgMaskUpdate(call, chgVars, off, cnt);
        }

        const std::size_t firstPos = run.front().stmtIdx;
        const std::size_t lastPos = run.back().stmtIdx;
        auto merged = mergeOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
            stmts[j].code.clear();
            stmts[j].origin.reset();
        }
        if (mode == ValMode::Zero) { ++stats.maskedZeroRuns; stats.maskedZeroElems += N; }
        else if (mode == ValMode::Contig) { ++stats.maskedCopyRuns; stats.maskedCopyElems += N; }
        else { ++stats.maskedMod8Runs; stats.maskedMod8Elems += N; }
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// Transform B2: Contiguous Masked Or-Pair State-Array Update (`grh_progsynth_masked_or_pair_u8`)
// Matches `N >= 8` adjacent blocks (e.g. `compute_node_118870` write #2):
//   {
//     std::uint8_t <pVar>{};
//     <pVar> = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[p0]) | (static_cast<std::uint32_t>(grh_storage_0[p1]) << 1)));
//     std::uint8_t <oVar>{};
//     <oVar> = static_cast<std::uint8_t>((static_cast<std::uint32_t>(<oldArr>[oldIdx]) | static_cast<std::uint32_t>(<pVar>)));
//     const bool grh_en = static_cast<bool>((<enArr>[enIdx] != 0));
//     auto& cell = <statePrefix>[dstIdx];
//     const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((<oVar>) & <mask>)));
//     const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);
//     <chgVar> |= static_cast<std::uint8_t>(next != cell);
//     cell = next;
//   }
// =============================================================================
struct MaskedOrPairEntry {
    std::size_t stmtIdx = 0;
    std::string pairPrefix;
    std::size_t pairIndex = 0;
    std::string oldPrefix;
    std::size_t oldIndex = 0;
    std::string enPrefix;
    std::size_t enIndex = 0;
    std::string dstPrefix;
    std::size_t dstIndex = 0;
    std::uint8_t valMask = 0xFFU;
    std::string chgVar;
};

std::optional<MaskedOrPairEntry> parseMaskedOrPair(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    std::size_t idx)
{
    if (idx >= stmts.size() || depths[idx] != 0) return std::nullopt;
    const auto& s = stmts[idx].code;
    if (s.find("__builtin_unpredictable(grh_en) ? grh_val : cell") == std::string::npos ||
        s.find(" << 1)") == std::string::npos)
        return std::nullopt;

    const auto lines = splitNonEmptyLines(s);
    if (lines.size() != 12 || lines[0] != "{" || lines[11] != "}") return std::nullopt;

    // L1: std::uint8_t <pVar>{};
    const auto pVarOpt = parseSimpleDeclLine(lines[1]);
    if (!pVarOpt) return std::nullopt;
    const std::string& pVar = *pVarOpt;

    // L2: <pVar> = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[p0]) | (static_cast<std::uint32_t>(grh_storage_0[p1]) << 1)));
    auto l2 = lines[2];
    if (!consumePrefix(l2, pVar) || !consumePrefix(l2, " = ") || !consumeSuffix(l2, ";")) return std::nullopt;
    auto rhs2 = unwrapStaticCast(l2);
    const auto bar2 = rhs2.find(" | ");
    if (bar2 == std::string_view::npos) return std::nullopt;
    const auto p0Ref = parseIndexedRef(rhs2.substr(0, bar2));
    auto p1Part = stripParens(rhs2.substr(bar2 + 3));
    if (!consumeSuffix(p1Part, " << 1")) return std::nullopt;
    const auto p1Ref = parseIndexedRef(p1Part);
    if (!p0Ref || !p1Ref || !p0Ref->prefix.starts_with("grh_storage_") || p1Ref->prefix != p0Ref->prefix ||
        p1Ref->index != p0Ref->index + 1U)
        return std::nullopt;

    // L3: std::uint8_t <oVar>{};
    const auto oVarOpt = parseSimpleDeclLine(lines[3]);
    if (!oVarOpt) return std::nullopt;
    const std::string& oVar = *oVarOpt;

    // L4: <oVar> = static_cast<std::uint8_t>((static_cast<std::uint32_t>(<oldRef>) | static_cast<std::uint32_t>(<pVar>)));
    auto l4 = lines[4];
    if (!consumePrefix(l4, oVar) || !consumePrefix(l4, " = ") || !consumeSuffix(l4, ";")) return std::nullopt;
    auto rhs4 = unwrapStaticCast(l4);
    const auto bar4 = rhs4.find(" | ");
    if (bar4 == std::string_view::npos) return std::nullopt;
    const auto oL = unwrapStaticCast(rhs4.substr(0, bar4));
    const auto oR = unwrapStaticCast(rhs4.substr(bar4 + 3));
    std::optional<IndexedRef> oldRef;
    if (oR == pVar) oldRef = parseIndexedRef(oL);
    else if (oL == pVar) oldRef = parseIndexedRef(oR);
    if (!oldRef || !(oldRef->prefix.starts_with("grh_ps_snap_") || oldRef->prefix.starts_with("grh_storage_")))
        return std::nullopt;

    // L5: const bool grh_en = static_cast<bool>((<enRef> != 0));
    auto l5 = lines[5];
    if (!consumePrefix(l5, "const bool grh_en = static_cast<bool>((") || !consumeSuffix(l5, " != 0));"))
        return std::nullopt;
    const auto enRef = parseIndexedRef(l5);
    if (!enRef || !(enRef->prefix.starts_with("grh_storage_") || enRef->prefix.starts_with("grh_ps_rowor_")))
        return std::nullopt;

    // L6: auto& cell = <dstRef>;
    auto l6 = lines[6];
    if (!consumePrefix(l6, "auto& cell = ") || !consumeSuffix(l6, ";")) return std::nullopt;
    const auto dstRef = parseIndexedRef(l6);
    if (!dstRef || !dstRef->prefix.starts_with("grh_state_")) return std::nullopt;

    // L7: const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((<oVar>) & <mask>)));
    auto l7 = lines[7];
    if (!consumePrefix(l7, "const auto grh_val = ") || !consumeSuffix(l7, ";")) return std::nullopt;
    auto rhs7 = unwrapStaticCast(l7);
    std::uint8_t valMask = 0xFFU;
    if (const auto amp = rhs7.rfind(" & "); amp != std::string_view::npos) {
        const auto m = parseUintLiteral(rhs7.substr(amp + 3));
        if (!m) return std::nullopt;
        valMask = static_cast<std::uint8_t>(*m & 0xFFULL);
        rhs7 = unwrapStaticCast(rhs7.substr(0, amp));
    }
    if (rhs7 != oVar) return std::nullopt;

    // L8: const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);
    if (lines[8] != "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);")
        return std::nullopt;

    // L9: <chgVar> |= static_cast<std::uint8_t>(next != cell);
    auto l9 = lines[9];
    const auto orPos = l9.find(" |= static_cast<std::uint8_t>(next != cell);");
    if (orPos == std::string_view::npos) return std::nullopt;
    const auto chgVar = trim(l9.substr(0, orPos));
    if (!isValidIdent(chgVar)) return std::nullopt;

    // L10: cell = next;
    if (lines[10] != "cell = next;") return std::nullopt;

    return MaskedOrPairEntry{
        idx, p0Ref->prefix, p0Ref->index, oldRef->prefix, oldRef->index,
        enRef->prefix, enRef->index, dstRef->prefix, dstRef->index,
        valMask, std::string(chgVar)
    };
}

bool runMaskedOrPairPass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    const auto depths = computeStatementEntryDepths(stmts);
    bool anyChanged = false;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto first = parseMaskedOrPair(stmts, depths, i);
        if (!first) { ++i; continue; }

        std::vector<MaskedOrPairEntry> run;
        run.push_back(std::move(*first));
        std::size_t cur = nextNonEmptyStmt(stmts, i + 1);
        while (cur < stmts.size()) {
            auto nxt = parseMaskedOrPair(stmts, depths, cur);
            if (!nxt) break;
            const auto& prev = run.back();
            if (nxt->pairPrefix != prev.pairPrefix || nxt->pairIndex != prev.pairIndex + 2U ||
                nxt->oldPrefix != prev.oldPrefix || nxt->oldIndex != prev.oldIndex + 1U ||
                nxt->enPrefix != prev.enPrefix || nxt->enIndex != prev.enIndex + 1U ||
                nxt->dstPrefix != prev.dstPrefix || nxt->dstIndex != prev.dstIndex + 1U ||
                nxt->valMask != prev.valMask)
                break;
            run.push_back(std::move(*nxt));
            cur = nextNonEmptyStmt(stmts, cur + 1);
        }

        if (run.size() < 8) {
            i = run.back().stmtIdx + 1;
            continue;
        }

        std::vector<std::string> chgVars;
        chgVars.reserve(run.size());
        for (const auto& e : run) chgVars.push_back(e.chgVar);

        std::string code;
        const std::size_t N = run.size();
        for (std::size_t off = 0; off < N; off += 64U) {
            const std::size_t cnt = std::min<std::size_t>(64U, N - off);
            const std::string call = "grh_progsynth_masked_or_pair_u8(&" + run[off].dstPrefix + "[" +
                std::to_string(run[off].dstIndex) + "], &" + run[off].oldPrefix + "[" +
                std::to_string(run[off].oldIndex) + "], &" + run[off].enPrefix + "[" +
                std::to_string(run[off].enIndex) + "], &" + run[off].pairPrefix + "[" +
                std::to_string(run[off].pairIndex) + "], " +
                maskLiteralForType(ElemType::U8, run.front().valMask) + ", " + std::to_string(cnt) + "U)";
            code += emitChgMaskUpdate(call, chgVars, off, cnt);
        }

        const std::size_t firstPos = run.front().stmtIdx;
        const std::size_t lastPos = run.back().stmtIdx;
        auto merged = mergeOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
            stmts[j].code.clear();
            stmts[j].origin.reset();
        }
        ++stats.maskedOrPairRuns;
        stats.maskedOrPairElems += N;
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// Transform C: Contiguous Guarded Strided-K State-Array Clear/Copy
// Matches `N >= 6` adjacent guarded blocks (each may span 1..K ModelStatements):
//   if ((grh_storage_0[en] != 0)) {
//     { auto& cell = <statePrefix>[dst + 0]; const auto next = <0 | srcArr[s+0](&m)>; chg |= (next != cell); cell = next; }
//     ... (K >= 1 contiguous cells, ALL same chgVar within block!)
//   }
// =============================================================================
struct GuardedBlockEntry {
    std::size_t firstStmt = 0;
    std::size_t lastStmt = 0;
    std::string enPrefix;
    std::size_t enIndex = 0;
    std::string dstPrefix;
    std::size_t dstIndex = 0;
    std::size_t kElems = 0;
    bool isZero = false;
    std::string srcPrefix;
    std::size_t srcIndex = 0;
    std::uint64_t valMask = ~std::uint64_t{0};
    std::string chgVar;
};

std::optional<GuardedBlockEntry> parseGuardedBlock(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    std::size_t startIdx)
{
    if (startIdx >= stmts.size() || depths[startIdx] != 0) return std::nullopt;
    auto firstTrim = trim(stmts[startIdx].code);
    if (!firstTrim.starts_with("if ((grh_storage_")) return std::nullopt;

    // Collect statements from `startIdx` until brace depth returns to 0!
    int d = 0;
    std::size_t endIdx = startIdx;
    std::string combined;
    while (endIdx < stmts.size()) {
        combined += stmts[endIdx].code;
        combined += '\n';
        d += braceDelta(stmts[endIdx].code);
        if (d < 0) return std::nullopt;
        if (d == 0) break;
        ++endIdx;
        if (endIdx - startIdx > 64) return std::nullopt;
    }
    if (d != 0 || endIdx >= stmts.size()) return std::nullopt;

    const auto lines = splitNonEmptyLines(combined);
    if (lines.size() < 8 || lines.back() != "}") return std::nullopt;

    // Header: `if ((grh_storage_N[<en>] != 0)) {`
    auto hdr = lines[0];
    if (!consumePrefix(hdr, "if ((") || !consumeSuffix(hdr, " != 0)) {")) return std::nullopt;
    const auto enRef = parseIndexedRef(hdr);
    if (!enRef || !enRef->prefix.starts_with("grh_storage_")) return std::nullopt;

    // Body lines `1 .. lines.size()-2` must be exact sequence of `K >= 1` 6-line blocks:
    //   {
    //   auto& cell = <statePrefix>[<dst>];
    //   const auto next = <rhs>;
    //   <chgVar> |= static_cast<std::uint8_t>(next != cell);
    //   cell = next;
    //   }
    const std::size_t bodyLines = lines.size() - 2;
    if (bodyLines == 0 || (bodyLines % 6U) != 0) return std::nullopt;
    const std::size_t K = bodyLines / 6U;
    if (K == 0 || K > 32) return std::nullopt;

    GuardedBlockEntry e;
    e.firstStmt = startIdx;
    e.lastStmt = endIdx;
    e.enPrefix = enRef->prefix;
    e.enIndex = enRef->index;
    e.kElems = K;

    for (std::size_t k = 0; k < K; ++k) {
        const std::size_t b = 1 + k * 6U;
        if (lines[b] != "{" || lines[b + 5] != "}" || lines[b + 4] != "cell = next;")
            return std::nullopt;

        auto lCell = lines[b + 1];
        if (!consumePrefix(lCell, "auto& cell = ") || !consumeSuffix(lCell, ";")) return std::nullopt;
        const auto dstRef = parseIndexedRef(lCell);
        if (!dstRef || !dstRef->prefix.starts_with("grh_state_")) return std::nullopt;

        auto lNext = lines[b + 2];
        if (!consumePrefix(lNext, "const auto next = ") || !consumeSuffix(lNext, ";")) return std::nullopt;
        auto rhs = unwrapStaticCast(lNext);
        bool curZero = false;
        std::string curSrcPfx;
        std::size_t curSrcIdx = 0;
        std::uint64_t curMask = ~std::uint64_t{0};

        if (auto lit = parseUintLiteral(rhs); lit && *lit == 0ULL) {
            curZero = true;
            curMask = 0ULL;
        } else {
            if (const auto amp = rhs.rfind(" & "); amp != std::string_view::npos) {
                const auto m = parseUintLiteral(rhs.substr(amp + 3));
                if (!m) return std::nullopt;
                curMask = *m;
                rhs = unwrapStaticCast(rhs.substr(0, amp));
            }
            const auto sRef = parseIndexedRef(rhs);
            if (!sRef || !sRef->prefix.starts_with("grh_storage_"))
                return std::nullopt;
            curSrcPfx = sRef->prefix;
            curSrcIdx = sRef->index;
        }

        auto lChg = lines[b + 3];
        const auto orPos = lChg.find(" |= static_cast<std::uint8_t>(next != cell);");
        if (orPos == std::string_view::npos) return std::nullopt;
        const auto curChg = trim(lChg.substr(0, orPos));
        if (!isValidIdent(curChg)) return std::nullopt;

        if (k == 0) {
            e.dstPrefix = dstRef->prefix;
            e.dstIndex = dstRef->index;
            e.isZero = curZero;
            e.srcPrefix = curSrcPfx;
            e.srcIndex = curSrcIdx;
            e.valMask = curMask;
            e.chgVar = std::string(curChg);
        } else {
            if (dstRef->prefix != e.dstPrefix || dstRef->index != e.dstIndex + k ||
                curZero != e.isZero || curChg != e.chgVar)
                return std::nullopt;
            if (!curZero && (curSrcPfx != e.srcPrefix || curSrcIdx != e.srcIndex + k || curMask != e.valMask))
                return std::nullopt;
        }
    }
    return e;
}

bool runGuardedStridedWritePass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    const auto depths = computeStatementEntryDepths(stmts);
    bool anyChanged = false;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto first = parseGuardedBlock(stmts, depths, i);
        if (!first) { ++i; continue; }

        std::vector<GuardedBlockEntry> run;
        run.push_back(std::move(*first));
        std::size_t cur = nextNonEmptyStmt(stmts, run.back().lastStmt + 1);
        while (cur < stmts.size()) {
            auto nxt = parseGuardedBlock(stmts, depths, cur);
            if (!nxt) break;
            const auto& prev = run.back();
            if (nxt->enPrefix != prev.enPrefix || nxt->enIndex != prev.enIndex + 1U ||
                nxt->kElems != prev.kElems ||
                nxt->dstPrefix != prev.dstPrefix || nxt->dstIndex != prev.dstIndex + prev.kElems ||
                nxt->isZero != prev.isZero)
                break;
            if (!prev.isZero &&
                (nxt->srcPrefix != prev.srcPrefix || nxt->srcIndex != prev.srcIndex + prev.kElems ||
                 nxt->valMask != prev.valMask))
                break;
            run.push_back(std::move(*nxt));
            cur = nextNonEmptyStmt(stmts, run.back().lastStmt + 1);
        }

        if (run.size() < 6) {
            i = run.back().lastStmt + 1;
            continue;
        }

        std::vector<std::string> chgVars;
        chgVars.reserve(run.size());
        for (const auto& e : run) chgVars.push_back(e.chgVar);

        std::string code;
        const std::size_t N = run.size();
        const std::size_t K = run.front().kElems;
        for (std::size_t off = 0; off < N; off += 64U) {
            const std::size_t cnt = std::min<std::size_t>(64U, N - off);
            const std::string dstArg = "&" + run[off].dstPrefix + "[" + std::to_string(run[off].dstIndex) + "]";
            const std::string enArg = "&" + run[off].enPrefix + "[" + std::to_string(run[off].enIndex) + "]";
            std::string call;
            if (run.front().isZero) {
                call = "grh_progsynth_sparse_zero_k(" + dstArg + ", " + enArg + ", " +
                       std::to_string(cnt) + "U, " + std::to_string(K) + "U)";
            } else {
                const std::string srcArg = "&" + run[off].srcPrefix + "[" + std::to_string(run[off].srcIndex) + "]";
                call = "grh_progsynth_sparse_copy_k(" + dstArg + ", " + enArg + ", " + srcArg + ", " +
                       std::to_string(run.front().valMask) + "ULL, " + std::to_string(cnt) + "U, " +
                       std::to_string(K) + "U)";
            }
            code += emitChgMaskUpdate(call, chgVars, off, cnt);
        }

        const std::size_t firstPos = run.front().firstStmt;
        const std::size_t lastPos = run.back().lastStmt;
        auto merged = mergeOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
            stmts[j].code.clear();
            stmts[j].origin.reset();
        }
        if (run.front().isZero) { ++stats.guardedZeroKRuns; stats.guardedZeroKBlocks += N; }
        else { ++stats.guardedCopyKRuns; stats.guardedCopyKBlocks += N; }
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// Transform D (P6E.1): Table-Driven 56-Bit Struct Packer (`grh_progsynth_pack56_table`)
// Collapses wide 56-bit struct gather + byte-packed `_BitInt(N*56)` assembly
// (e.g. `compute_node_115053` `318` ROB entries: `48.8 KB` -> `~0.8 KB`) into
// a compact `.rodata` `GrhPsPack56Desc[N]` table + single out-of-line loop call!
// =============================================================================
struct Pack56Entry {
    std::size_t bitStmt = 0;
    std::size_t aliasStmt = 0;
    std::size_t gatherStmt = 0;
    std::string preservedWbnzDecl;
    std::string varBit;
    std::string varAlias;
    std::string varPacked;
    std::string s0Prefix;
    std::string s1Prefix;
    std::uint32_t i0 = 0;
    std::uint32_t i1 = 0;
    std::uint32_t i2 = 0;
    std::uint32_t i3 = 0;
    std::uint32_t i4 = 0;
    std::uint16_t wIdx = 0;
    std::uint16_t wBit = 0;
};

bool runPack56Pass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats, std::size_t& uid) {
    if (!core::generationFlag("progsynth-pack56", true)) return false;
    // Quick bailout if function doesn't have both wbnz and 7-byte memcpy assembly.
    bool hasWbnz = false, hasMem7 = false;
    for (const auto& st : stmts) {
        if (!hasWbnz && st.code.find("grh_progsynth_wide_byte_nz_mask(") != std::string::npos) hasWbnz = true;
        if (!hasMem7 && st.code.find(", &grh_v, 7); }") != std::string::npos) hasMem7 = true;
        if (hasWbnz && hasMem7) break;
    }
    if (!hasWbnz || !hasMem7) return false;

    const auto depths = computeStatementEntryDepths(stmts);
    const auto idStats = buildIdentStats(stmts);

    std::vector<std::string> wbnzNames;
    std::vector<std::size_t> wbnzDefStmts;
    std::unordered_map<std::string, std::uint16_t> wbnzNameToIdx;
    std::unordered_map<std::string, Pack56Entry> packedMap;

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        const auto lines = splitNonEmptyLines(stmts[i].code);
        if (lines.empty()) continue;

        std::string_view bitLine;
        std::string curWbnzDecl;
        if (lines.size() == 2 && lines[0].starts_with("const std::uint64_t grh_ps_wbnz_") &&
            lines[0].find("grh_progsynth_wide_byte_nz_mask(") != std::string_view::npos) {
            curWbnzDecl = std::string(lines[0]);
            bitLine = lines[1];
        } else if (lines.size() == 1 && lines[0].find("grh_ps_wbnz_") != std::string_view::npos &&
                   lines[0].find(" >> ") != std::string_view::npos) {
            bitLine = lines[0];
        } else {
            continue;
        }

        // Parse `<varBit> = static_cast<std::uint8_t>(static_cast<std::uint8_t>((<wbnzVar> >> <bit>U) & 1U));`
        auto lb = bitLine;
        const auto eqBit = lb.find(" = ");
        if (eqBit == std::string_view::npos || !consumeSuffix(lb, ";")) continue;
        const std::string varBit(trim(lb.substr(0, eqBit)));
        if (!varBit.starts_with("grh_l_")) continue;
        auto rhsBit = unwrapStaticCast(lb.substr(eqBit + 3));
        const auto amp1 = rhsBit.rfind(" & ");
        if (amp1 == std::string_view::npos) continue;
        const auto mask1 = parseUintLiteral(rhsBit.substr(amp1 + 3));
        if (!mask1 || *mask1 != 1ULL) continue;
        auto shPart = stripParens(rhsBit.substr(0, amp1));
        const auto shPos = shPart.rfind(" >> ");
        if (shPos == std::string_view::npos) continue;
        const std::string wbnzVar(trim(shPart.substr(0, shPos)));
        const auto bitNum = parseUintLiteral(shPart.substr(shPos + 4));
        if (!bitNum || *bitNum >= 64ULL || !wbnzVar.starts_with("grh_ps_wbnz_")) continue;

        // Register wbnz declaration if present.
        if (!curWbnzDecl.empty() && !wbnzNameToIdx.contains(wbnzVar)) {
            wbnzNameToIdx[wbnzVar] = static_cast<std::uint16_t>(wbnzNames.size());
            wbnzNames.push_back(wbnzVar);
            wbnzDefStmts.push_back(i);
        }
        const auto wIt = wbnzNameToIdx.find(wbnzVar);
        if (wIt == wbnzNameToIdx.end()) continue;

        // Next statement: `<varAlias> = static_cast<std::uint8_t>(<varBit>);`
        const std::size_t idxAlias = nextNonEmptyStmt(stmts, i + 1);
        if (idxAlias >= stmts.size() || depths[idxAlias] != 0) continue;
        const auto linesA = splitNonEmptyLines(stmts[idxAlias].code);
        if (linesA.size() != 1) continue;
        auto la = linesA[0];
        const auto eqA = la.find(" = ");
        if (eqA == std::string_view::npos || !consumeSuffix(la, ";")) continue;
        const std::string varAlias(trim(la.substr(0, eqA)));
        if (!varAlias.starts_with("grh_l_") || unwrapStaticCast(la.substr(eqA + 3)) != varBit) continue;

        // Next statement: `<varPacked> = static_cast<std::uint64_t>((... 6 OR terms ...));`
        const std::size_t idxG = nextNonEmptyStmt(stmts, idxAlias + 1);
        if (idxG >= stmts.size() || depths[idxG] != 0) continue;
        const auto linesG = splitNonEmptyLines(stmts[idxG].code);
        if (linesG.size() != 1) continue;
        auto lg = linesG[0];
        const auto eqG = lg.find(" = ");
        if (eqG == std::string_view::npos || !consumeSuffix(lg, ";")) continue;
        const std::string varPacked(trim(lg.substr(0, eqG)));
        if (!varPacked.starts_with("grh_l_")) continue;
        auto rhsG = unwrapStaticCast(lg.substr(eqG + 3));

        // Split top-level ` | ` terms (expect exactly 6 terms at shifts 0, 8, 24, 32, 40, 48).
        std::vector<std::string_view> terms;
        {
            int par = 0;
            std::size_t start = 0;
            for (std::size_t p = 0; p + 2 < rhsG.size(); ++p) {
                if (rhsG[p] == '(') ++par;
                else if (rhsG[p] == ')') --par;
                else if (par == 0 && rhsG.substr(p, 3) == " | ") {
                    terms.push_back(stripParens(rhsG.substr(start, p - start)));
                    start = p + 3;
                    p += 2;
                }
            }
            terms.push_back(stripParens(rhsG.substr(start)));
        }
        if (terms.size() != 6) continue;

        auto parseTermAny = [&](std::string_view t, int expectedShift) -> std::optional<IndexedRef> {
            t = stripParens(t);
            if (expectedShift != 0) {
                const auto sp = t.rfind(" << ");
                if (sp == std::string_view::npos) return std::nullopt;
                const auto sv = parseUintLiteral(t.substr(sp + 4));
                if (!sv || *sv != static_cast<std::uint64_t>(expectedShift)) return std::nullopt;
                t = unwrapStaticCast(t.substr(0, sp));
            } else {
                t = unwrapStaticCast(t);
            }
            auto ref = parseIndexedRef(t);
            if (!ref || !ref->prefix.starts_with("grh_storage_")) return std::nullopt;
            return ref;
        };

        const auto r0 = parseTermAny(terms[0], 0);
        const auto r1 = parseTermAny(terms[1], 8);
        const auto r2 = parseTermAny(terms[2], 24);
        const auto r3 = parseTermAny(terms[3], 32);
        const auto r4 = parseTermAny(terms[4], 40);
        if (!r0 || !r1 || !r2 || !r3 || !r4) continue;
        if (r2->prefix != r0->prefix || r3->prefix != r0->prefix || r4->prefix != r0->prefix) continue;
        // Term 5: `static_cast<std::uint64_t>(<varAlias>) << 48`
        auto t5 = stripParens(terms[5]);
        const auto sp5 = t5.rfind(" << ");
        if (sp5 == std::string_view::npos) continue;
        const auto sv5 = parseUintLiteral(t5.substr(sp5 + 4));
        if (!sv5 || *sv5 != 48ULL || unwrapStaticCast(t5.substr(0, sp5)) != varAlias) continue;

        // Soundness: varBit & varAlias must be strictly single-use (count <= 3: decl + def + 1 use)!
        const auto itB = idStats.find(varBit);
        const auto itA = idStats.find(varAlias);
        if (itB == idStats.end() || itB->second.count > 3 || itB->second.lastStmt != idxAlias) continue;
        if (itA == idStats.end() || itA->second.count > 3 || itA->second.lastStmt != idxG) continue;

        packedMap[varPacked] = Pack56Entry{
            i, idxAlias, idxG, std::move(curWbnzDecl), varBit, varAlias, varPacked,
            r0->prefix, r1->prefix,
            static_cast<std::uint32_t>(r0->index), static_cast<std::uint32_t>(r1->index),
            static_cast<std::uint32_t>(r2->index), static_cast<std::uint32_t>(r3->index),
            static_cast<std::uint32_t>(r4->index), wIt->second, static_cast<std::uint16_t>(*bitNum)
        };
    }

    if (packedMap.size() < 32) return false;

    // 2. Find the `_BitInt(N*56)` assembly statement that packs `N >= 32` entries via 7-byte memcpy!
    bool anyChanged = false;
    std::unordered_set<std::string> deadDecls;
    for (std::size_t sIdx = 0; sIdx < stmts.size(); ++sIdx) {
        if (depths[sIdx] != 0) continue;
        const std::string& code = stmts[sIdx].code;
        if (code.find("auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_") == std::string::npos ||
            code.find(", &grh_v, 7); }") == std::string::npos)
            continue;

        const auto lines = splitNonEmptyLines(code);
        std::size_t bpLine = SIZE_MAX;
        std::size_t elseLine = SIZE_MAX;
        std::string asmName;
        std::uint64_t asmBits = 0;
        for (std::size_t l = 0; l < lines.size(); ++l) {
            if (lines[l].starts_with("unsigned _BitInt(") && lines[l].find("grh_c_assembly_") != std::string_view::npos) {
                const auto rp = lines[l].find(") ");
                if (rp != std::string_view::npos) {
                    if (auto w = parseUintLiteral(lines[l].substr(17, rp - 17))) asmBits = *w;
                    const auto eq = lines[l].find(" = 0;");
                    if (eq != std::string_view::npos) asmName = std::string(trim(lines[l].substr(rp + 2, eq - rp - 2)));
                }
            }
            if (lines[l].starts_with("auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&")) bpLine = l;
            if (bpLine != SIZE_MAX && elseLine == SIZE_MAX && lines[l] == "} else {") elseLine = l;
        }
        if (bpLine == SIZE_MAX || elseLine == SIZE_MAX || asmName.empty() || asmBits == 0) continue;

        const std::size_t N = elseLine - bpLine - 1;
        if (N < 32 || asmBits != N * 56ULL) continue;

        // Parse every `{ const std::uint64_t grh_v = static_cast<std::uint64_t>(<var>); std::memcpy(grh_bp + <k*7>, &grh_v, 7); }`
        std::vector<const Pack56Entry*> ordered;
        ordered.reserve(N);
        bool allMatched = true;
        for (std::size_t k = 0; k < N; ++k) {
            auto ln = lines[bpLine + 1 + k];
            constexpr std::string_view kPfx = "{ const std::uint64_t grh_v = static_cast<std::uint64_t>(";
            if (!consumePrefix(ln, kPfx)) { allMatched = false; break; }
            const auto closeV = ln.find("); std::memcpy(grh_bp + ");
            if (closeV == std::string_view::npos) { allMatched = false; break; }
            const std::string varName(trim(ln.substr(0, closeV)));
            auto tail = ln.substr(closeV + 24);
            if (!consumeSuffix(tail, ", &grh_v, 7); }")) { allMatched = false; break; }
            const auto off = parseUintLiteral(tail);
            if (!off || *off != k * 7ULL) { allMatched = false; break; }
            const auto it = packedMap.find(varName);
            if (it == packedMap.end()) { allMatched = false; break; }
            // Soundness: varPacked must ONLY be used in this assembly statement (decl + def + 2 uses in if/else)!
            const auto idIt = idStats.find(varName);
            if (idIt == idStats.end() || idIt->second.lastStmt != sIdx || idIt->second.count > 4) {
                allMatched = false;
                break;
            }
            // Must be defined before sIdx and share storage prefixes!
            if (it->second.gatherStmt >= sIdx) { allMatched = false; break; }
            if (!ordered.empty() && (it->second.s0Prefix != ordered[0]->s0Prefix ||
                                     it->second.s1Prefix != ordered[0]->s1Prefix)) {
                allMatched = false;
                break;
            }
            ordered.push_back(&it->second);
        }
        if (!allMatched) continue;

        // Soundness: verify NO intervening statement between earliest bitStmt and sIdx mutates storage/state!
        std::size_t minStmt = sIdx;
        std::unordered_set<std::size_t> ownStmts;
        ownStmts.reserve(ordered.size() * 3U + 4U);
        for (const auto* e : ordered) {
            minStmt = std::min(minStmt, e->bitStmt);
            ownStmts.insert(e->bitStmt);
            ownStmts.insert(e->aliasStmt);
            ownStmts.insert(e->gatherStmt);
        }
        bool cleanRange = true;
        for (std::size_t j = minStmt; j < sIdx; ++j) {
            if (ownStmts.contains(j)) continue;
            const auto& c = stmts[j].code;
            const bool hasNonReadonlyPs =
                c.find("grh_progsynth_") != std::string::npos &&
                c.find("grh_progsynth_wide_byte_nz_mask(") == std::string::npos;
            if (c.find("_dpic_") != std::string::npos ||
                ((c.find("grh_storage_") != std::string::npos || c.find("grh_state_") != std::string::npos) &&
                 (c.find("] = ") != std::string::npos || c.find("] |= ") != std::string::npos ||
                  c.find("] &= ") != std::string::npos || c.find("] ^= ") != std::string::npos ||
                  c.find("memcpy(&grh_storage_") != std::string::npos ||
                  c.find("memcpy(&grh_state_") != std::string::npos ||
                  c.find("memset(&grh_storage_") != std::string::npos ||
                  c.find("memset(&grh_state_") != std::string::npos ||
                  hasNonReadonlyPs))) {
                cleanRange = false;
                break;
            }
        }
        if (!cleanRange) continue;

        std::vector<std::string> localWbnzNames;
        std::unordered_map<std::uint16_t, std::uint16_t> wIdxRemap;
        bool wbnzDominates = true;
        for (const auto* e : ordered) {
            if (e->wIdx >= wbnzDefStmts.size() || wbnzDefStmts[e->wIdx] >= sIdx) {
                wbnzDominates = false;
                break;
            }
            if (!wIdxRemap.contains(e->wIdx)) {
                wIdxRemap[e->wIdx] = static_cast<std::uint16_t>(localWbnzNames.size());
                localWbnzNames.push_back(wbnzNames[e->wIdx]);
            }
        }
        if (!wbnzDominates || localWbnzNames.empty()) continue;

        // Find the publish destination `<dstVar>` at the end of the assembly statement:
        //   `const auto& next = <asmName>;`
        //   `if constexpr (...) std::memcpy(&<dstVar>, &next, <N*7>); else <dstVar> = ...;`
        std::string dstVar;
        for (std::size_t l = elseLine + 1; l < lines.size(); ++l) {
            const auto mp = lines[l].find("std::memcpy(&");
            if (mp != std::string_view::npos) {
                const auto comma = lines[l].find(", &next, ", mp + 13);
                if (comma != std::string_view::npos) {
                    dstVar = std::string(trim(lines[l].substr(mp + 13, comma - mp - 13)));
                    break;
                }
            }
        }
        if (dstVar.empty() || !isValidIdent(dstVar)) continue;

        // Build replacement statement packing directly into `<dstVar>` via static constexpr descriptor table!
        const std::size_t id = uid++;
        std::string out;
        out.reserve(512 + N * 44);
        out += "{\n";
        out += "const std::uint64_t grh_ps_p56_wbnz_" + std::to_string(id) + "[" + std::to_string(localWbnzNames.size()) + "] = {";
        for (std::size_t w = 0; w < localWbnzNames.size(); ++w) {
            if (w) out += ", ";
            out += localWbnzNames[w];
        }
        out += "};\n";
        out += "static constexpr GrhPsPack56Desc grh_ps_p56_" + std::to_string(id) + "[" + std::to_string(N) + "] = {\n";
        for (std::size_t k = 0; k < N; ++k) {
            const auto& e = *ordered[k];
            out += "    {" + std::to_string(e.i0) + "U," + std::to_string(e.i1) + "U," +
                   std::to_string(e.i2) + "U," + std::to_string(e.i3) + "U," +
                   std::to_string(e.i4) + "U," + std::to_string(wIdxRemap.at(e.wIdx)) + "U," +
                   std::to_string(e.wBit) + "U},\n";
        }
        out += "};\n";
        out += dstVar + " = 0;\n";
        out += "grh_progsynth_pack56_table(&" + ordered[0]->s0Prefix + "[0], &" +
               ordered[0]->s1Prefix + "[0], grh_ps_p56_wbnz_" +
               std::to_string(id) + ", grh_ps_p56_" + std::to_string(id) + ", " +
               std::to_string(N) + "U, reinterpret_cast<std::uint8_t*>(&" + dstVar + "));\n";
        out += "}\n";

        // Erase all dead gather/alias/bit statements (preserving any `const std::uint64_t grh_ps_wbnz_K = ...;`
        // declaration line in place!) and replace assembly statement!
        for (const auto* e : ordered) {
            if (!e->preservedWbnzDecl.empty()) {
                stmts[e->bitStmt].code = e->preservedWbnzDecl + "\n";
            } else {
                stmts[e->bitStmt].code.clear();
                stmts[e->bitStmt].origin.reset();
            }
            stmts[e->aliasStmt].code.clear();
            stmts[e->aliasStmt].origin.reset();
            stmts[e->gatherStmt].code.clear();
            stmts[e->gatherStmt].origin.reset();
            deadDecls.insert(e->varBit);
            deadDecls.insert(e->varAlias);
            deadDecls.insert(e->varPacked);
        }
        stmts[sIdx].code = std::move(out);
        ++stats.pack56Tables;
        stats.pack56Entries += N;
        anyChanged = true;
    }

    if (anyChanged) {
        stripDeadDeclLines(stmts, deadDecls);
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// Transform E (P6E.3): Contiguous Byte-Pack `memcpy` Loop Compression
// Inside `if constexpr (std::endian::native == std::endian::little)` byte-pack
// blocks (e.g. `compute_node_115052_segment_1`: `207` reverse copies of
// `frame.grh_locals_1[206 - i]` at stride `9`), collapses `>= 16` consecutive
// identical-stride memcpy lines into a tight `for` loop!
// =============================================================================
struct MemcpyPackLine {
    std::string typeStr;
    std::string arrExpr;
    std::size_t arrIdx = 0;
    std::size_t dstOff = 0;
    std::size_t copyBytes = 0;
};

std::optional<MemcpyPackLine> parseMemcpyPackLine(std::string_view ln) {
    ln = trim(ln);
    if (!consumePrefix(ln, "{ const ")) return std::nullopt;
    const auto vPos = ln.find(" grh_v = static_cast<");
    if (vPos == std::string_view::npos) return std::nullopt;
    const std::string ty(trim(ln.substr(0, vPos)));
    ln.remove_prefix(vPos + 21);
    if (!consumePrefix(ln, ty) || !consumePrefix(ln, ">(")) return std::nullopt;
    const auto mPos = ln.find("); std::memcpy(grh_bp + ");
    if (mPos == std::string_view::npos) return std::nullopt;
    const auto expr = trim(ln.substr(0, mPos));
    // Parse `<arrExpr>[<constIdx>]` where `<arrExpr>` may contain `.` (e.g. `frame.grh_locals_1`)!
    if (expr.empty() || expr.back() != ']') return std::nullopt;
    const auto lb = expr.rfind('[');
    if (lb == std::string_view::npos || lb == 0) return std::nullopt;
    const auto arrIdxOpt = parseUintLiteral(expr.substr(lb + 1, expr.size() - lb - 2));
    if (!arrIdxOpt) return std::nullopt;
    const auto arrExpr = trim(expr.substr(0, lb));
    for (char c : arrExpr) if (!isIdentChar(c) && c != '.') return std::nullopt;

    auto tail = ln.substr(mPos + 24);
    const auto mid = tail.find(", &grh_v, ");
    if (mid == std::string_view::npos || !consumeSuffix(tail, "); }")) return std::nullopt;
    const auto dstOffOpt = parseUintLiteral(tail.substr(0, mid));
    const auto bytesOpt = parseUintLiteral(tail.substr(mid + 10));
    if (!dstOffOpt || !bytesOpt || *bytesOpt == 0) return std::nullopt;
    return MemcpyPackLine{ty, std::string(arrExpr), static_cast<std::size_t>(*arrIdxOpt),
                          static_cast<std::size_t>(*dstOffOpt), static_cast<std::size_t>(*bytesOpt)};
}

bool runMemcpyLoopPass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    if (!core::generationFlag("progsynth-memcpy-loop", true)) return false;
    bool anyChanged = false;
    for (auto& st : stmts) {
        if (st.code.find("std::memcpy(grh_bp + ") == std::string::npos) continue;
        const auto lines = splitNonEmptyLines(st.code);
        if (lines.size() < 20) continue;

        std::string rebuilt;
        bool stmtChanged = false;
        std::size_t i = 0;
        while (i < lines.size()) {
            auto first = parseMemcpyPackLine(lines[i]);
            if (!first) {
                rebuilt.append(lines[i]);
                rebuilt.push_back('\n');
                ++i;
                continue;
            }
            std::vector<MemcpyPackLine> run;
            run.push_back(std::move(*first));
            int step = 0; // +1 or -1
            std::size_t j = i + 1;
            while (j < lines.size()) {
                auto nxt = parseMemcpyPackLine(lines[j]);
                if (!nxt) break;
                const auto& prev = run.back();
                if (nxt->typeStr != prev.typeStr || nxt->arrExpr != prev.arrExpr ||
                    nxt->copyBytes != prev.copyBytes || nxt->dstOff != prev.dstOff + prev.copyBytes)
                    break;
                if (step == 0) {
                    if (nxt->arrIdx == prev.arrIdx + 1U) step = 1;
                    else if (prev.arrIdx > 0 && nxt->arrIdx + 1U == prev.arrIdx) step = -1;
                    else break;
                } else if (step == 1 && nxt->arrIdx != prev.arrIdx + 1U) {
                    break;
                } else if (step == -1 && !(prev.arrIdx > 0 && nxt->arrIdx + 1U == prev.arrIdx)) {
                    break;
                }
                run.push_back(std::move(*nxt));
                ++j;
            }
            if (run.size() >= 16) {
                const auto& f = run.front();
                const std::string idxExpr = (step == 1)
                    ? (std::to_string(f.arrIdx) + "U + grh_mi")
                    : (std::to_string(f.arrIdx) + "U - grh_mi");
                rebuilt += "for (std::size_t grh_mi = 0; grh_mi < " + std::to_string(run.size()) + "U; ++grh_mi) {\n";
                rebuilt += "    const " + f.typeStr + " grh_v = static_cast<" + f.typeStr + ">(" +
                           f.arrExpr + "[" + idxExpr + "]);\n";
                rebuilt += "    std::memcpy(grh_bp + " + std::to_string(f.dstOff) + "U + grh_mi * " +
                           std::to_string(f.copyBytes) + "U, &grh_v, " + std::to_string(f.copyBytes) + "U);\n";
                rebuilt += "}\n";
                ++stats.memcpyLoops;
                stats.memcpyLoopElems += run.size();
                stmtChanged = true;
            } else {
                for (std::size_t k = i; k < j; ++k) {
                    rebuilt.append(lines[k]);
                    rebuilt.push_back('\n');
                }
            }
            i = j;
        }
        if (stmtChanged) {
            st.code = std::move(rebuilt);
            anyChanged = true;
        }
    }
    return anyChanged;
}

// =============================================================================
// Transform F (P6E-m6b.1): Contiguous Array-to-Array Copy Coalescer (`grh_progsynth_copy_n`)
// Collapses N >= 16 adjacent depth-0 scalar copies:
//   `<dstPfx>[d0 + i] = [static_cast<T>](<srcPfx>[s0 + i]);`
// (e.g. `compute_node_127739_segment_0` 1,024 copies, `compute_node_94351` 12,288 copies,
// `compute_node_85789` 12,193 copies!) into ONE `grh_progsynth_copy_n(&dst[d0], &src[s0], N)`.
// =============================================================================
struct ArrayCopyEntry {
    std::size_t stmtIdx = 0;
    std::string dstPrefix;
    std::size_t dstIndex = 0;
    std::string srcPrefix;
    std::size_t srcIndex = 0;
};

std::optional<ArrayCopyEntry> parseArrayCopyStmt(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    std::size_t idx)
{
    if (idx >= stmts.size() || depths[idx] != 0) return std::nullopt;
    const auto& s = stmts[idx].code;
    if (s.find("] = ") == std::string::npos) return std::nullopt;
    const auto lines = splitNonEmptyLines(s);
    if (lines.size() != 1) return std::nullopt;
    auto ln = lines[0];
    if (!consumeSuffix(ln, ";")) return std::nullopt;
    const auto eq = ln.find(" = ");
    if (eq == std::string_view::npos) return std::nullopt;
    const auto dstRef = parseIndexedRef(ln.substr(0, eq));
    if (!dstRef) return std::nullopt;
    if (!dstRef->prefix.starts_with("frame.grh_locals_")) return std::nullopt;
    const auto srcRef = parseIndexedRef(ln.substr(eq + 3));
    if (!srcRef) return std::nullopt;
    if (!(srcRef->prefix.starts_with("grh_state_") || srcRef->prefix.starts_with("grh_storage_")))
        return std::nullopt;
    if (dstRef->prefix == srcRef->prefix) return std::nullopt;
    return ArrayCopyEntry{idx, dstRef->prefix, dstRef->index, srcRef->prefix, srcRef->index};
}

bool runArrayCopyPass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    if (!core::generationFlag("progsynth-array-copy", true)) return false;
    const auto depths = computeStatementEntryDepths(stmts);
    bool anyChanged = false;
    std::size_t i = 0;
    while (i < stmts.size()) {
        auto first = parseArrayCopyStmt(stmts, depths, i);
        if (!first) { ++i; continue; }
        std::vector<ArrayCopyEntry> run;
        run.push_back(std::move(*first));
        std::size_t cur = nextNonEmptyStmt(stmts, i + 1);
        while (cur < stmts.size()) {
            auto nxt = parseArrayCopyStmt(stmts, depths, cur);
            if (!nxt) break;
            const auto& prev = run.back();
            if (nxt->dstPrefix != prev.dstPrefix || nxt->dstIndex != prev.dstIndex + 1U ||
                nxt->srcPrefix != prev.srcPrefix || nxt->srcIndex != prev.srcIndex + 1U)
                break;
            run.push_back(std::move(*nxt));
            cur = nextNonEmptyStmt(stmts, cur + 1);
        }
        if (run.size() < 16) {
            i = run.back().stmtIdx + 1;
            continue;
        }
        const std::size_t firstPos = run.front().stmtIdx;
        const std::size_t lastPos = run.back().stmtIdx;
        std::string code = "grh_progsynth_copy_n(&" + run.front().dstPrefix + "[" +
            std::to_string(run.front().dstIndex) + "], &" + run.front().srcPrefix + "[" +
            std::to_string(run.front().srcIndex) + "], " + std::to_string(run.size()) + "U);\n";
        auto merged = mergeOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
            stmts[j].code.clear();
            stmts[j].origin.reset();
        }
        ++stats.arrayCopyRuns;
        stats.arrayCopyElems += run.size();
        anyChanged = true;
        i = lastPos + 1;
    }
    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// Transform G (P6E-m6b.2): Sparse AVX-512 2-Bit Saturating Counter Bank (`grh_progsynth_sat2_update_u8`)
// Collapses N >= 8 adjacent 3-op saturating counter blocks (setVal / satDec / satInc)
// in `compute_node_127739_segment_3..8` (`126.5 KB` -> `~1 KB`, zero RFOs on idle entries!).
// =============================================================================
struct Sat2Entry {
    std::size_t stmtIdx = 0;
    std::string dstPrefix;
    std::size_t dstIndex = 0;
    std::string oldPrefix;
    std::size_t oldIndex = 0;
    std::string enPrefix;
    std::size_t enIndex = 0;
    std::string stepExpr;
    std::uint8_t setVal = 0;
    std::uint8_t mask = 0;
    std::string chgVar;
    std::string chgCast;
};

std::optional<Sat2Entry> parseSat2Entry(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    std::size_t idx)
{
    if (idx >= stmts.size() || depths[idx] != 0) return std::nullopt;
    const auto& s = stmts[idx].code;
    if (s.find("auto grh_cur = cell;") == std::string::npos ||
        s.find(" == 0x3ULL);") == std::string::npos)
        return std::nullopt;
    const auto lines = splitNonEmptyLines(s);
    if (lines.size() != 34) return std::nullopt;
    if (lines[0] != "{" || lines[2] != "auto grh_cur = cell;" || lines[3] != "{" ||
        lines[7] != "}" || lines[8] != "{" || lines[18] != "}" || lines[19] != "{" ||
        lines[29] != "}" || lines[30] != "const auto next = grh_cur;" ||
        lines[32] != "cell = next;" || lines[33] != "}")
        return std::nullopt;

    constexpr std::string_view kCurUpdate =
        "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);";
    if (lines[6] != kCurUpdate || lines[17] != kCurUpdate || lines[28] != kCurUpdate)
        return std::nullopt;

    // L1: `auto& cell = <dst>;`
    auto l1 = lines[1];
    if (!consumePrefix(l1, "auto& cell = ") || !consumeSuffix(l1, ";")) return std::nullopt;
    const auto dstRef = parseIndexedRef(l1);
    if (!dstRef || !dstRef->prefix.starts_with("grh_state_")) return std::nullopt;

    auto parseEnLine = [](std::string_view ln) -> std::optional<IndexedRef> {
        if (!consumePrefix(ln, "const bool grh_en = static_cast<bool>((") ||
            !consumeSuffix(ln, " != 0));"))
            return std::nullopt;
        return parseIndexedRef(ln);
    };
    const auto en0Ref = parseEnLine(lines[4]);
    const auto en1Ref = parseEnLine(lines[15]);
    const auto en2Ref = parseEnLine(lines[26]);
    if (!en0Ref || !en1Ref || !en2Ref) return std::nullopt;
    if (en1Ref->prefix != en0Ref->prefix || en2Ref->prefix != en0Ref->prefix ||
        en1Ref->index != en0Ref->index + 1U || en2Ref->index != en0Ref->index + 2U)
        return std::nullopt;

    // L5: `const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((<setVal>) & <mask>)));`
    auto l5 = lines[5];
    if (!consumePrefix(l5, "const auto grh_val = ") || !consumeSuffix(l5, ";")) return std::nullopt;
    auto rhs5 = unwrapStaticCast(l5);
    const auto amp5 = rhs5.rfind(" & ");
    if (amp5 == std::string_view::npos) return std::nullopt;
    const auto setVal = parseUintLiteral(stripParens(rhs5.substr(0, amp5)));
    const auto maskVal = parseUintLiteral(stripParens(rhs5.substr(amp5 + 3)));
    if (!setVal || !maskVal || *setVal > 255ULL || *maskVal == 0ULL || *maskVal > 255ULL) return std::nullopt;

    // Sub-block 1 (lines 9..16): saturating decrement
    const auto vA = parseSimpleDeclLine(lines[9]);
    const auto vB = parseSimpleDeclLine(lines[11]);
    const auto vC = parseSimpleDeclLine(lines[13]);
    if (!vA || !vB || !vC) return std::nullopt;

    // L10: `<vA> = static_cast<std::uint8_t>((<old> != 0));`
    auto l10 = lines[10];
    if (!consumePrefix(l10, *vA) || !consumePrefix(l10, " = ") || !consumeSuffix(l10, ";")) return std::nullopt;
    auto rhs10 = unwrapStaticCast(l10);
    if (!consumeSuffix(rhs10, " != 0")) return std::nullopt;
    const auto oldRef = parseIndexedRef(rhs10);
    if (!oldRef || oldRef->prefix == dstRef->prefix || en0Ref->prefix == dstRef->prefix) return std::nullopt;
    const std::string oldStr = oldRef->prefix + "[" + std::to_string(oldRef->index) + "]";

    // L12: `<vB> = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(<old>) - static_cast<std::uint32_t>(<step>))) & <mask>));`
    auto l12 = lines[12];
    if (!consumePrefix(l12, *vB) || !consumePrefix(l12, " = ") || !consumeSuffix(l12, ";")) return std::nullopt;
    auto rhs12 = unwrapStaticCast(l12);
    const auto amp12 = rhs12.rfind(" & ");
    if (amp12 == std::string_view::npos) return std::nullopt;
    const auto m12 = parseUintLiteral(stripParens(rhs12.substr(amp12 + 3)));
    if (!m12 || *m12 != *maskVal) return std::nullopt;
    auto subExpr = stripParens(rhs12.substr(0, amp12));
    const auto minusPos = subExpr.find(" - ");
    if (minusPos == std::string_view::npos) return std::nullopt;
    if (unwrapStaticCast(subExpr.substr(0, minusPos)) != oldStr) return std::nullopt;
    const std::string stepExpr(unwrapStaticCast(subExpr.substr(minusPos + 3)));
    if (stepExpr.empty() || stepExpr.find(dstRef->prefix) != std::string::npos) return std::nullopt;

    // L14: `<vC> = static_cast<std::uint8_t>((__builtin_unpredictable((<vA> != 0)) ? <vB> : <old>));`
    const std::string expectL14 = *vC + " = static_cast<std::uint8_t>((__builtin_unpredictable((" +
        *vA + " != 0)) ? " + *vB + " : " + oldStr + "));";
    if (lines[14] != expectL14) return std::nullopt;

    // L16: `const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((<vC>) & <mask>)));`
    auto l16 = lines[16];
    if (!consumePrefix(l16, "const auto grh_val = ") || !consumeSuffix(l16, ";")) return std::nullopt;
    auto rhs16 = unwrapStaticCast(l16);
    const auto amp16 = rhs16.rfind(" & ");
    if (amp16 == std::string_view::npos || stripParens(rhs16.substr(0, amp16)) != *vC) return std::nullopt;
    const auto m16 = parseUintLiteral(stripParens(rhs16.substr(amp16 + 3)));
    if (!m16 || *m16 != *maskVal) return std::nullopt;

    // Sub-block 2 (lines 20..27): saturating increment
    const auto vD = parseSimpleDeclLine(lines[20]);
    const auto vE = parseSimpleDeclLine(lines[22]);
    const auto vF = parseSimpleDeclLine(lines[24]);
    if (!vD || !vE || !vF) return std::nullopt;

    // L21: `<vD> = static_cast<std::uint8_t>(<old> == <mask>);`
    auto l21 = lines[21];
    if (!consumePrefix(l21, *vD) || !consumePrefix(l21, " = ") || !consumeSuffix(l21, ";")) return std::nullopt;
    auto rhs21 = unwrapStaticCast(l21);
    const auto eq21 = rhs21.find(" == ");
    if (eq21 == std::string_view::npos || trim(rhs21.substr(0, eq21)) != oldStr) return std::nullopt;
    const auto m21 = parseUintLiteral(trim(rhs21.substr(eq21 + 4)));
    if (!m21 || *m21 != *maskVal) return std::nullopt;

    // L23: `<vE> = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(<old>) + static_cast<std::uint32_t>(<step>))) & <mask>));`
    auto l23 = lines[23];
    if (!consumePrefix(l23, *vE) || !consumePrefix(l23, " = ") || !consumeSuffix(l23, ";")) return std::nullopt;
    auto rhs23 = unwrapStaticCast(l23);
    const auto amp23 = rhs23.rfind(" & ");
    if (amp23 == std::string_view::npos) return std::nullopt;
    const auto m23 = parseUintLiteral(stripParens(rhs23.substr(amp23 + 3)));
    if (!m23 || *m23 != *maskVal) return std::nullopt;
    auto addExpr = stripParens(rhs23.substr(0, amp23));
    const auto plusPos = addExpr.find(" + ");
    if (plusPos == std::string_view::npos) return std::nullopt;
    if (unwrapStaticCast(addExpr.substr(0, plusPos)) != oldStr ||
        unwrapStaticCast(addExpr.substr(plusPos + 3)) != stepExpr)
        return std::nullopt;

    // L25: `<vF> = static_cast<std::uint8_t>((__builtin_unpredictable((<vD> != 0)) ? <old> : <vE>));`
    const std::string expectL25 = *vF + " = static_cast<std::uint8_t>((__builtin_unpredictable((" +
        *vD + " != 0)) ? " + oldStr + " : " + *vE + "));";
    if (lines[25] != expectL25) return std::nullopt;

    // L27: `const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((<vF>) & <mask>)));`
    auto l27 = lines[27];
    if (!consumePrefix(l27, "const auto grh_val = ") || !consumeSuffix(l27, ";")) return std::nullopt;
    auto rhs27 = unwrapStaticCast(l27);
    const auto amp27 = rhs27.rfind(" & ");
    if (amp27 == std::string_view::npos || stripParens(rhs27.substr(0, amp27)) != *vF) return std::nullopt;
    const auto m27 = parseUintLiteral(stripParens(rhs27.substr(amp27 + 3)));
    if (!m27 || *m27 != *maskVal) return std::nullopt;

    // L31: `<chgVar> |= static_cast<std::uint{8,64}_t>(next != cell);`
    auto l31 = lines[31];
    std::string chgCast;
    std::size_t orPos = l31.find(" |= static_cast<std::uint64_t>(next != cell);");
    if (orPos != std::string_view::npos) {
        chgCast = "std::uint64_t";
    } else {
        orPos = l31.find(" |= static_cast<std::uint8_t>(next != cell);");
        if (orPos == std::string_view::npos) return std::nullopt;
        chgCast = "std::uint8_t";
    }
    const auto chgVar = trim(l31.substr(0, orPos));
    if (!isValidIdent(chgVar)) return std::nullopt;

    return Sat2Entry{
        idx, dstRef->prefix, dstRef->index, oldRef->prefix, oldRef->index,
        en0Ref->prefix, en0Ref->index, stepExpr,
        static_cast<std::uint8_t>(*setVal), static_cast<std::uint8_t>(*maskVal),
        std::string(chgVar), std::move(chgCast)
    };
}

bool runSat2UpdatePass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    if (!core::generationFlag("progsynth-sat2-update", true)) return false;
    bool hasHint = false;
    for (const auto& st : stmts) {
        if (st.code.find(" == 0x3ULL);") != std::string::npos) { hasHint = true; break; }
    }
    if (!hasHint) return false;

    const auto depths = computeStatementEntryDepths(stmts);
    bool anyChanged = false;
    std::size_t i = 0;
    while (i < stmts.size()) {
        auto first = parseSat2Entry(stmts, depths, i);
        if (!first) { ++i; continue; }
        std::vector<Sat2Entry> run;
        run.push_back(std::move(*first));
        std::size_t cur = nextNonEmptyStmt(stmts, i + 1);
        while (cur < stmts.size()) {
            auto nxt = parseSat2Entry(stmts, depths, cur);
            if (!nxt) break;
            const auto& prev = run.back();
            if (nxt->dstPrefix != prev.dstPrefix || nxt->dstIndex != prev.dstIndex + 1U ||
                nxt->oldPrefix != prev.oldPrefix || nxt->oldIndex != prev.oldIndex + 1U ||
                nxt->enPrefix != prev.enPrefix || nxt->enIndex != prev.enIndex + 3U ||
                nxt->stepExpr != prev.stepExpr || nxt->setVal != prev.setVal ||
                nxt->mask != prev.mask || nxt->chgVar != prev.chgVar)
                break;
            run.push_back(std::move(*nxt));
            cur = nextNonEmptyStmt(stmts, cur + 1);
        }
        if (run.size() < 8) {
            i = run.back().stmtIdx + 1;
            continue;
        }
        const auto& f = run.front();
        const std::size_t firstPos = f.stmtIdx;
        const std::size_t lastPos = run.back().stmtIdx;
        std::string code = f.chgVar + " |= static_cast<" + f.chgCast +
            ">(grh_progsynth_sat2_update_u8(&" + f.dstPrefix + "[" + std::to_string(f.dstIndex) +
            "], &" + f.oldPrefix + "[" + std::to_string(f.oldIndex) + "], &" +
            f.enPrefix + "[" + std::to_string(f.enIndex) + "], static_cast<std::uint8_t>(" +
            f.stepExpr + "), static_cast<std::uint8_t>(" + std::to_string(f.setVal) +
            "U), static_cast<std::uint8_t>(" + std::to_string(f.mask) + "U), " +
            std::to_string(run.size()) + "U));\n";
        auto merged = mergeOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
            stmts[j].code.clear();
            stmts[j].origin.reset();
        }
        ++stats.sat2Runs;
        stats.sat2Elems += run.size();
        anyChanged = true;
        i = lastPos + 1;
    }
    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// Transform H (P6E-m6b.3): Priority-3 Gated Enable Bank (`grh_progsynth_prio3_gate[_s4]_u8`)
// Collapses contiguous (`dst+3, src+3`) OR periodic 4-tuple (`dst+12, src+stride`)
// 6-statement priority-3 gated enable tuples in `compute_node_127739_segment_{1,2,3}`!
// =============================================================================
struct Prio3Tuple {
    std::size_t stmtsIdx[6]{};
    std::string dstPrefix;
    std::size_t dstIndex = 0;
    std::string srcPrefix;
    std::size_t srcIndex = 0;
    std::string gateExpr;
    std::optional<IndexedRef> gateRef;
    std::string tmp1;
    std::string tmp2;
    std::string tmp3;
};

std::optional<Prio3Tuple> parsePrio3Tuple(
    const std::vector<emit::ModelStatement>& stmts,
    const std::vector<int>& depths,
    const std::unordered_map<std::string, IdentStats>& idStats,
    std::size_t i0)
{
    std::size_t idx[6]{};
    idx[0] = i0;
    for (int k = 0; k < 6; ++k) {
        if (k > 0) idx[k] = nextNonEmptyStmt(stmts, idx[k - 1] + 1);
        if (idx[k] >= stmts.size() || depths[idx[k]] != 0) return std::nullopt;
    }
    std::string_view ln[6];
    for (int k = 0; k < 6; ++k) {
        const auto ls = splitNonEmptyLines(stmts[idx[k]].code);
        if (ls.size() != 1) return std::nullopt;
        ln[k] = ls[0];
    }
    // Quick filter on stmt 1: `!= 0) & `
    if (ln[1].find(" != 0) & ") == std::string_view::npos ||
        ln[4].find(" != 0) & ") == std::string_view::npos)
        return std::nullopt;

    auto parseAndStmt = [](std::string_view l) -> std::optional<std::tuple<std::string_view, std::string_view, std::string_view>> {
        if (!consumeSuffix(l, ";")) return std::nullopt;
        const auto eq = l.find(" = ");
        if (eq == std::string_view::npos) return std::nullopt;
        const auto lhs = trim(l.substr(0, eq));
        const auto rhs = unwrapStaticCast(l.substr(eq + 3));
        const auto amp = rhs.find(" & ");
        if (amp == std::string_view::npos) return std::nullopt;
        return std::make_tuple(lhs, unwrapStaticCast(rhs.substr(0, amp)), unwrapStaticCast(rhs.substr(amp + 3)));
    };

    // S0: `dst[d+0] = (src[s+0] & gate);`
    const auto s0 = parseAndStmt(ln[0]);
    if (!s0) return std::nullopt;
    const auto d0Ref = parseIndexedRef(std::get<0>(*s0));
    const auto src0Ref = parseIndexedRef(std::get<1>(*s0));
    if (!d0Ref || !src0Ref || !d0Ref->prefix.starts_with("frame.grh_locals_")) return std::nullopt;
    const std::string gateExpr(std::get<2>(*s0));
    if (gateExpr.empty()) return std::nullopt;
    const std::string src0Str = src0Ref->prefix + "[" + std::to_string(src0Ref->index) + "]";
    const std::string src1Str = src0Ref->prefix + "[" + std::to_string(src0Ref->index + 1U) + "]";
    const std::string src2Str = src0Ref->prefix + "[" + std::to_string(src0Ref->index + 2U) + "]";

    // S1: `tmp1 = static_cast<std::uint8_t>((!(src[s+0] != 0) & src[s+1]));`
    auto l1 = ln[1];
    const auto eq1 = l1.find(" = ");
    if (eq1 == std::string_view::npos || !consumeSuffix(l1, ";")) return std::nullopt;
    const std::string tmp1(trim(l1.substr(0, eq1)));
    if (!tmp1.starts_with("grh_l_")) return std::nullopt;
    const std::string expectS1 = "static_cast<std::uint8_t>((!(" + src0Str + " != 0) & " + src1Str + "))";
    if (trim(l1.substr(eq1 + 3)) != expectS1) return std::nullopt;

    // S2: `dst[d+1] = (tmp1 & gate);`
    const auto s2 = parseAndStmt(ln[2]);
    if (!s2) return std::nullopt;
    const auto d1Ref = parseIndexedRef(std::get<0>(*s2));
    if (!d1Ref || d1Ref->prefix != d0Ref->prefix || d1Ref->index != d0Ref->index + 1U ||
        std::get<1>(*s2) != tmp1 || std::get<2>(*s2) != gateExpr)
        return std::nullopt;

    // S3: `tmp2 = (src[s+0] | src[s+1]);`
    auto l3 = ln[3];
    const auto eq3 = l3.find(" = ");
    if (eq3 == std::string_view::npos || !consumeSuffix(l3, ";")) return std::nullopt;
    const std::string tmp2(trim(l3.substr(0, eq3)));
    if (!tmp2.starts_with("grh_l_")) return std::nullopt;
    auto rhs3 = unwrapStaticCast(l3.substr(eq3 + 3));
    const auto bar3 = rhs3.find(" | ");
    if (bar3 == std::string_view::npos ||
        unwrapStaticCast(rhs3.substr(0, bar3)) != src0Str ||
        unwrapStaticCast(rhs3.substr(bar3 + 3)) != src1Str)
        return std::nullopt;

    // S4: `tmp3 = static_cast<std::uint8_t>((!(tmp2 != 0) & src[s+2]));`
    auto l4 = ln[4];
    const auto eq4 = l4.find(" = ");
    if (eq4 == std::string_view::npos || !consumeSuffix(l4, ";")) return std::nullopt;
    const std::string tmp3(trim(l4.substr(0, eq4)));
    if (!tmp3.starts_with("grh_l_")) return std::nullopt;
    const std::string expectS4 = "static_cast<std::uint8_t>((!(" + tmp2 + " != 0) & " + src2Str + "))";
    if (trim(l4.substr(eq4 + 3)) != expectS4) return std::nullopt;

    // S5: `dst[d+2] = (tmp3 & gate);`
    const auto s5 = parseAndStmt(ln[5]);
    if (!s5) return std::nullopt;
    const auto d2Ref = parseIndexedRef(std::get<0>(*s5));
    if (!d2Ref || d2Ref->prefix != d0Ref->prefix || d2Ref->index != d0Ref->index + 2U ||
        std::get<1>(*s5) != tmp3 || std::get<2>(*s5) != gateExpr)
        return std::nullopt;

    // Soundness: tmp1, tmp2, tmp3 must be strictly single-use within this 6-stmt tuple!
    auto checkLocal = [&](const std::string& v, std::size_t expectedLast) {
        const auto it = idStats.find(v);
        return it != idStats.end() && it->second.count <= 3 && it->second.lastStmt == expectedLast;
    };
    if (!checkLocal(tmp1, idx[2]) || !checkLocal(tmp2, idx[4]) || !checkLocal(tmp3, idx[5]))
        return std::nullopt;

    Prio3Tuple t;
    for (int k = 0; k < 6; ++k) t.stmtsIdx[k] = idx[k];
    t.dstPrefix = d0Ref->prefix;
    t.dstIndex = d0Ref->index;
    t.srcPrefix = src0Ref->prefix;
    t.srcIndex = src0Ref->index;
    t.gateExpr = gateExpr;
    t.gateRef = parseIndexedRef(gateExpr);
    t.tmp1 = tmp1;
    t.tmp2 = tmp2;
    t.tmp3 = tmp3;
    return t;
}

bool runPrio3GatePass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    if (!core::generationFlag("progsynth-prio3-gate", true)) return false;
    bool hasHint = false;
    for (const auto& st : stmts) {
        if (st.code.find(" != 0) & frame.grh_locals_") != std::string::npos) { hasHint = true; break; }
    }
    if (!hasHint) return false;

    const auto depths = computeStatementEntryDepths(stmts);
    const auto idStats = buildIdentStats(stmts);
    std::unordered_set<std::string> deadDecls;
    bool anyChanged = false;

    // Collect all valid prio3 tuples in statement order.
    std::vector<Prio3Tuple> tuples;
    std::size_t i = 0;
    while (i < stmts.size()) {
        if (auto t = parsePrio3Tuple(stmts, depths, idStats, i)) {
            i = t->stmtsIdx[5] + 1;
            tuples.push_back(std::move(*t));
        } else {
            ++i;
        }
    }
    if (tuples.size() < 8) return false;

    auto isAdjacent = [&](const Prio3Tuple& a, const Prio3Tuple& b) {
        return nextNonEmptyStmt(stmts, a.stmtsIdx[5] + 1) == b.stmtsIdx[0] &&
               a.dstPrefix == b.dstPrefix && a.srcPrefix == b.srcPrefix &&
               a.gateExpr == b.gateExpr && b.dstIndex == a.dstIndex + 3U;
    };

    auto disjointFromDst = [](const std::string& dstPfx, std::size_t d0, std::size_t dEnd,
                              const std::string& srcPfx, std::size_t s0, std::size_t sEnd,
                              const std::optional<IndexedRef>& gateRef) {
        if (dstPfx == srcPfx && !(dEnd <= s0 || sEnd <= d0)) return false;
        if (gateRef && gateRef->prefix == dstPfx && gateRef->index >= d0 && gateRef->index < dEnd)
            return false;
        return true;
    };

    std::size_t tIdx = 0;
    while (tIdx < tuples.size()) {
        // 1. Try maximal contiguous `(dst+3, src+3)` run (`N >= 8`).
        std::size_t cEnd = tIdx + 1;
        while (cEnd < tuples.size() && isAdjacent(tuples[cEnd - 1], tuples[cEnd]) &&
               tuples[cEnd].srcIndex == tuples[cEnd - 1].srcIndex + 3U) {
            ++cEnd;
        }
        const std::size_t cLen = cEnd - tIdx;
        if (cLen >= 8) {
            const auto& f = tuples[tIdx];
            const std::size_t d0 = f.dstIndex, dEnd = d0 + cLen * 3U;
            const std::size_t s0 = f.srcIndex, sEnd = s0 + cLen * 3U;
            if (disjointFromDst(f.dstPrefix, d0, dEnd, f.srcPrefix, s0, sEnd, f.gateRef)) {
                const std::size_t firstPos = f.stmtsIdx[0];
                const std::size_t lastPos = tuples[cEnd - 1].stmtsIdx[5];
                std::string code = "grh_progsynth_prio3_gate_u8(&" + f.dstPrefix + "[" +
                    std::to_string(d0) + "], &" + f.srcPrefix + "[" + std::to_string(s0) +
                    "], static_cast<std::uint8_t>(" + f.gateExpr + "), " + std::to_string(cLen) + "U);\n";
                auto merged = mergeOrigins(stmts, firstPos, lastPos);
                stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
                for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
                    stmts[j].code.clear();
                    stmts[j].origin.reset();
                }
                for (std::size_t k = tIdx; k < cEnd; ++k) {
                    deadDecls.insert(tuples[k].tmp1);
                    deadDecls.insert(tuples[k].tmp2);
                    deadDecls.insert(tuples[k].tmp3);
                }
                ++stats.prio3Runs;
                stats.prio3Tuples += cLen;
                anyChanged = true;
                tIdx = cEnd;
                continue;
            }
        }

        // 2. Try maximal periodic 4-tuple stride run (`G >= 4` groups of 4 contiguous tuples,
        //    where `dst` advances by `+12` and `src` advances by constant `srcGroupStride >= 12`!).
        auto isGroup4 = [&](std::size_t p) {
            if (p + 3 >= tuples.size()) return false;
            for (std::size_t k = 1; k < 4; ++k) {
                if (!isAdjacent(tuples[p + k - 1], tuples[p + k]) ||
                    tuples[p + k].srcIndex != tuples[p + k - 1].srcIndex + 3U)
                    return false;
            }
            return true;
        };
        if (isGroup4(tIdx) && isGroup4(tIdx + 4) && isAdjacent(tuples[tIdx + 3], tuples[tIdx + 4]) &&
            tuples[tIdx + 4].srcIndex > tuples[tIdx].srcIndex + 12U) {
            const std::size_t stride = tuples[tIdx + 4].srcIndex - tuples[tIdx].srcIndex;
            std::size_t gCnt = 2;
            while (isGroup4(tIdx + gCnt * 4) &&
                   isAdjacent(tuples[tIdx + gCnt * 4 - 1], tuples[tIdx + gCnt * 4]) &&
                   tuples[tIdx + gCnt * 4].srcIndex == tuples[tIdx].srcIndex + gCnt * stride) {
                ++gCnt;
            }
            if (gCnt >= 4) {
                const auto& f = tuples[tIdx];
                const std::size_t totalTup = gCnt * 4U;
                const std::size_t d0 = f.dstIndex, dEnd = d0 + totalTup * 3U;
                const std::size_t s0 = f.srcIndex, sEnd = s0 + (gCnt - 1U) * stride + 12U;
                if (disjointFromDst(f.dstPrefix, d0, dEnd, f.srcPrefix, s0, sEnd, f.gateRef)) {
                    const std::size_t firstPos = f.stmtsIdx[0];
                    const std::size_t lastPos = tuples[tIdx + totalTup - 1].stmtsIdx[5];
                    std::string code = "grh_progsynth_prio3_gate_s4_u8(&" + f.dstPrefix + "[" +
                        std::to_string(d0) + "], &" + f.srcPrefix + "[" + std::to_string(s0) +
                        "], " + std::to_string(stride) + "U, static_cast<std::uint8_t>(" +
                        f.gateExpr + "), " + std::to_string(gCnt) + "U);\n";
                    auto merged = mergeOrigins(stmts, firstPos, lastPos);
                    stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
                    for (std::size_t j = firstPos + 1; j <= lastPos; ++j) {
                        stmts[j].code.clear();
                        stmts[j].origin.reset();
                    }
                    for (std::size_t k = tIdx; k < tIdx + totalTup; ++k) {
                        deadDecls.insert(tuples[k].tmp1);
                        deadDecls.insert(tuples[k].tmp2);
                        deadDecls.insert(tuples[k].tmp3);
                    }
                    ++stats.prio3Runs;
                    stats.prio3Tuples += totalTup;
                    anyChanged = true;
                    tIdx += totalTup;
                    continue;
                }
            }
        }
        ++tIdx;
    }

    if (anyChanged) {
        stripDeadDeclLines(stmts, deadDecls);
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    }
    return anyChanged;
}

// =============================================================================
// Transform I (P7E-2a): Wide 1-Bit-per-Byte AVX-512 Bit-Packer (`grh_progsynth_pack_bits_u8`)
// Collapses contiguous multi-word `_BitInt(W)` bit-packing (e.g. `compute_node_122821_segment_4`
// `4,096` lines -> ONE out-of-line AVX-512 call, 100% bit-exact for all 8-bit values 0..255!).
// =============================================================================
bool runWideBitPackPass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    if (!core::generationFlag("progsynth-bitpack", true)) return false;
    bool anyChanged = false;

    for (auto& st : stmts) {
        if (st.code.find("_word |= static_cast<std::uint64_t>(") == std::string::npos ||
            st.code.find("unsigned _BitInt(") == std::string::npos)
            continue;

        const auto lines = splitNonEmptyLines(st.code);
        if (lines.size() < 134) continue;

        // Locate `unsigned _BitInt(<W>) <asmName> = 0;` and `std::uint64_t <asmName>_word = 0;`
        std::size_t declLine = SIZE_MAX;
        std::uint64_t asmBits = 0;
        std::string asmName;
        for (std::size_t l = 0; l + 2 < lines.size(); ++l) {
            if (lines[l].starts_with("unsigned _BitInt(") && lines[l].ends_with(" = 0;")) {
                const auto rp = lines[l].find(") ");
                if (rp != std::string_view::npos) {
                    if (auto w = parseUintLiteral(lines[l].substr(17, rp - 17))) {
                        auto nm = trim(lines[l].substr(rp + 2, lines[l].size() - rp - 7));
                        const std::string expectWordDecl = "std::uint64_t " + std::string(nm) + "_word = 0;";
                        if (nm.starts_with("grh_c_assembly_") && lines[l + 1] == expectWordDecl) {
                            declLine = l;
                            asmBits = *w;
                            asmName = std::string(nm);
                            break;
                        }
                    }
                }
            }
        }
        if (declLine == SIZE_MAX || asmBits < 128ULL || (asmBits % 64ULL) != 0ULL) continue;
        const std::size_t numWords = static_cast<std::size_t>(asmBits / 64ULL);

        const std::string wordVar = asmName + "_word";
        const std::string wordOrPfx = wordVar + " |= static_cast<std::uint64_t>(";
        const std::string wordResetLine = wordVar + " = 0;";
        const std::string asmOrPfx = asmName + " |= static_cast<unsigned _BitInt(" + std::to_string(asmBits) + ")>(";

        // Parse ALL `numWords` 64-bit word blocks starting at `declLine + 2`.
        std::size_t cur = declLine + 2;
        std::string srcPrefix;
        std::size_t startIdx = 0;
        int step = 0; // +1 forward, -1 reverse
        bool matchedAll = true;

        for (std::size_t w = 0; w < numWords; ++w) {
            if (cur + 65 > lines.size()) { matchedAll = false; break; }
            for (unsigned k = 0; k < 64U; ++k) {
                auto ln = lines[cur + k];
                if (!consumePrefix(ln, wordOrPfx)) { matchedAll = false; break; }
                const std::string sfx = ") << " + std::to_string(k) + ";";
                if (!consumeSuffix(ln, sfx)) { matchedAll = false; break; }
                const auto ref = parseIndexedRef(ln);
                if (!ref || !(ref->prefix.starts_with("frame.grh_locals_") ||
                              ref->prefix.starts_with("grh_storage_") ||
                              ref->prefix.starts_with("grh_state_"))) {
                    matchedAll = false;
                    break;
                }
                const std::size_t bitIdx = w * 64U + k;
                if (bitIdx == 0) {
                    srcPrefix = ref->prefix;
                    startIdx = ref->index;
                } else {
                    if (ref->prefix != srcPrefix) { matchedAll = false; break; }
                    if (bitIdx == 1) {
                        if (ref->index == startIdx + 1U) step = 1;
                        else if (startIdx > 0 && ref->index + 1U == startIdx) step = -1;
                        else { matchedAll = false; break; }
                    } else if (step == 1) {
                        if (ref->index != startIdx + bitIdx) { matchedAll = false; break; }
                    } else {
                        if (startIdx < bitIdx || ref->index != startIdx - bitIdx) { matchedAll = false; break; }
                    }
                }
            }
            if (!matchedAll) break;
            cur += 64;

            // Flush line: `<asmName> |= static_cast<unsigned _BitInt(W)>([scalarActivityMask(]<wordVar>[)]) << <w*64>;`
            auto fl = lines[cur++];
            if (!consumePrefix(fl, asmOrPfx)) { matchedAll = false; break; }
            const std::string flSfx = ") << " + std::to_string(w * 64U) + ";";
            if (!consumeSuffix(fl, flSfx)) { matchedAll = false; break; }
            if (fl != wordVar && fl != ("scalarActivityMask(" + wordVar + ")")) {
                matchedAll = false;
                break;
            }
            if (w + 1 < numWords) {
                if (cur >= lines.size() || lines[cur] != wordResetLine) { matchedAll = false; break; }
                ++cur;
            }
        }
        if (!matchedAll || step == 0) continue;

        const std::size_t totalBits = numWords * 64U;
        const std::size_t loIdx = (step == 1) ? startIdx : (startIdx + 1U - totalBits);
        const bool isRev = (step == -1);

        std::string rebuilt;
        rebuilt.reserve(512 + (lines.size() - cur + declLine + 1) * 64);
        for (std::size_t l = 0; l <= declLine; ++l) {
            rebuilt.append(lines[l]);
            rebuilt.push_back('\n');
        }
        rebuilt += "if constexpr (std::endian::native == std::endian::little) {\n";
        rebuilt += "    grh_progsynth_pack_bits_u8(&" + srcPrefix + "[" + std::to_string(loIdx) + "], " +
                   std::to_string(numWords) + "U, " + (isRev ? "true" : "false") +
                   ", reinterpret_cast<std::uint64_t*>(&" + asmName + "));\n";
        rebuilt += "} else {\n";
        rebuilt += "    for (std::size_t grh_bw = 0; grh_bw < " + std::to_string(numWords) + "U; ++grh_bw) {\n";
        rebuilt += "        std::uint64_t grh_w = 0;\n";
        rebuilt += "        for (unsigned grh_bk = 0; grh_bk < 64U; ++grh_bk) {\n";
        rebuilt += "            grh_w |= static_cast<std::uint64_t>(" + srcPrefix + "[" +
                   (isRev ? (std::to_string(startIdx) + "U - (grh_bw * 64U + grh_bk)")
                          : (std::to_string(loIdx) + "U + grh_bw * 64U + grh_bk")) +
                   "]) << grh_bk;\n";
        rebuilt += "        }\n";
        rebuilt += "        " + asmName + " |= static_cast<unsigned _BitInt(" + std::to_string(asmBits) +
                   ")>(grh_w) << (grh_bw * 64U);\n";
        rebuilt += "    }\n}\n";
        for (std::size_t l = cur; l < lines.size(); ++l) {
            rebuilt.append(lines[l]);
            rebuilt.push_back('\n');
        }
        st.code = std::move(rebuilt);
        ++stats.bitPackRuns;
        stats.bitPackWords += numWords;
        anyChanged = true;
    }
    return anyChanged;
}

// =============================================================================
// Transform J (P7E-2b): Contiguous Forward/Reverse Assembly Array Copy (`grh_progsynth_rev_copy_u8`)
// Collapses N >= 16 adjacent lines `<asmArr>[d0 + k] = <srcArr>[s0 ± k];` inside assembly blocks
// (e.g. `compute_node_122821_segment_4` 4,096 reverse copies -> ONE AVX-512 call!).
// =============================================================================
bool runArrayRevCopyPass(std::vector<emit::ModelStatement>& stmts, ArrayLoopOptStats& stats) {
    if (!core::generationFlag("progsynth-revcopy", true)) return false;
    bool anyChanged = false;

    for (auto& st : stmts) {
        if (st.code.find("std::array<std::uint8_t,") == std::string::npos ||
            st.code.find("grh_c_assembly_") == std::string::npos)
            continue;
        const auto lines = splitNonEmptyLines(st.code);
        if (lines.size() < 20) continue;

        struct ElemCopy {
            std::string dstPfx;
            std::size_t dstIdx = 0;
            std::string srcPfx;
            std::size_t srcIdx = 0;
        };
        auto parseLine = [](std::string_view ln) -> std::optional<ElemCopy> {
            if (!consumeSuffix(ln, ";")) return std::nullopt;
            const auto eq = ln.find(" = ");
            if (eq == std::string_view::npos) return std::nullopt;
            const auto dst = parseIndexedRef(ln.substr(0, eq));
            if (!dst || !dst->prefix.starts_with("grh_c_assembly_")) return std::nullopt;
            const auto src = parseIndexedRef(ln.substr(eq + 3));
            if (!src || src->prefix == dst->prefix) return std::nullopt;
            if (!(src->prefix.starts_with("frame.grh_locals_") ||
                  src->prefix.starts_with("grh_storage_") ||
                  src->prefix.starts_with("grh_state_")))
                return std::nullopt;
            return ElemCopy{dst->prefix, dst->index, src->prefix, src->index};
        };

        std::string rebuilt;
        rebuilt.reserve(st.code.size());
        bool stmtChanged = false;
        std::size_t i = 0;
        while (i < lines.size()) {
            auto first = parseLine(lines[i]);
            if (!first) {
                rebuilt.append(lines[i]);
                rebuilt.push_back('\n');
                ++i;
                continue;
            }
            std::vector<ElemCopy> run;
            run.push_back(std::move(*first));
            int step = 0;
            std::size_t j = i + 1;
            while (j < lines.size()) {
                auto nxt = parseLine(lines[j]);
                if (!nxt) break;
                const auto& prev = run.back();
                if (nxt->dstPfx != prev.dstPfx || nxt->srcPfx != prev.srcPfx ||
                    nxt->dstIdx != prev.dstIdx + 1U)
                    break;
                if (step == 0) {
                    if (nxt->srcIdx == prev.srcIdx + 1U) step = 1;
                    else if (prev.srcIdx > 0 && nxt->srcIdx + 1U == prev.srcIdx) step = -1;
                    else break;
                } else if (step == 1 && nxt->srcIdx != prev.srcIdx + 1U) {
                    break;
                } else if (step == -1 && !(prev.srcIdx > 0 && nxt->srcIdx + 1U == prev.srcIdx)) {
                    break;
                }
                run.push_back(std::move(*nxt));
                ++j;
            }
            if (run.size() >= 16) {
                const auto& f = run.front();
                if (step == 1) {
                    rebuilt += "grh_progsynth_copy_n(&" + f.dstPfx + "[" + std::to_string(f.dstIdx) +
                               "], &" + f.srcPfx + "[" + std::to_string(f.srcIdx) + "], " +
                               std::to_string(run.size()) + "U);\n";
                } else {
                    const std::size_t loIdx = f.srcIdx + 1U - run.size();
                    rebuilt += "grh_progsynth_rev_copy_u8(&" + f.dstPfx + "[" + std::to_string(f.dstIdx) +
                               "], &" + f.srcPfx + "[" + std::to_string(loIdx) + "], " +
                               std::to_string(run.size()) + "U);\n";
                }
                ++stats.revCopyRuns;
                stats.revCopyElems += run.size();
                stmtChanged = true;
            } else {
                for (std::size_t k = i; k < j; ++k) {
                    rebuilt.append(lines[k]);
                    rebuilt.push_back('\n');
                }
            }
            i = j;
        }
        if (stmtChanged) {
            st.code = std::move(rebuilt);
            anyChanged = true;
        }
    }
    return anyChanged;
}


} // namespace

ArrayLoopOptStats optimizeNodeFunctions(std::vector<emit::ModelFunction>& functions,
                                        const std::unordered_set<std::string>& bytePools,
                                        std::size_t threads) {
    ArrayLoopOptStats stats;
    if (!core::generationFlag("progsynth-array-loop", true)) return stats;

    // Phase-13 Wave 13 (`P13E-1`, default ON): Cross-function & single-function Pack72 direct-DPI packing!
    // Must run on the full function list before per-function passes so segmented `segment_0` + `segment_1`
    // producers/consumers can fuse directly into `arg_1`.
    std::size_t globalP13Uid = 0;
    p13_detail::runPack72DirectDpiPass(functions, stats, globalP13Uid);

    // From here on, each pass owns just one function and its local uid.
    const auto optimize = [&](emit::ModelFunction& fn, ArrayLoopOptStats& stats) {
        if (fn.isPublic) return;
        const bool isNodeOrBatch =
            fn.name.starts_with("compute_node_") || fn.name.starts_with("p_compute_batch_");
        const bool isSharedHelper =
            fn.name.starts_with("compute_shared_");
        if (!isNodeOrBatch && !isSharedHelper)
            return;

        bool touched = false;
        std::size_t uid = 0;

        if (isSharedHelper) {
            // Phase-8 Wave 8.2 + 8.1 + Wave 15B:
            // - Segmented shared helpers (`compute_shared_*_seg_*`) store statements directly in `fn.statements`
            //   (just like `compute_node_*_segment_*`), so run whole-function P82 + P15 + P13 + P81 passes!
            // - Non-segmented shared helpers (`compute_shared_*`, `compute_shared_mask_*`) store the row body
            //   inside a single multi-line ModelStatement, so split (and descend into `if ((pendingByte & K) != 0)`)!
            if (fn.statements.size() >= 16) {
                if (p82_detail::runP82NodePasses(fn.statements, stats, uid)) touched = true;
                if (p15_detail::runP15PrePasses(fn.statements, stats, uid, /*allowDeclSweep=*/true)) touched = true;
                if (p13_detail::runP13NodePasses(fn.statements, stats, uid)) touched = true;
                if (p9_detail::runP9Passes(fn.statements, stats, uid, true, bytePools)) touched = true;
                if (p11_detail::runP11Passes(fn.statements, stats, uid, /*isSharedHelper=*/true)) touched = true;
                if (p15_detail::runP15PostPasses(fn.statements, stats, uid, /*allowDeclSweep=*/true)) touched = true;
                if (p8_detail::runAffinePredicateVecPass(fn.statements, stats, uid)) touched = true;
                if (p8_detail::runShiftFreePredicatePass(fn.statements, stats, uid)) touched = true;
                if (p8_detail::runSparseStructuredWritePass(fn.statements, stats, uid)) touched = true;
                if (w16_detail::runW16GuardedConePasses(fn.statements, stats, uid)) touched = true;
            } else {
                for (auto& st : fn.statements) {
                    if (st.code.size() < 256 || st.code.find('\n') == std::string::npos) continue;
                    if (core::generationFlag("progsynth-p15-slp", true) &&
                        st.code.find("if ((pendingByte & ") != std::string::npos) {
                        if (p9_detail::optimizePendingByteArms(st.code, [&](std::vector<emit::ModelStatement>& arm) {
                                bool c = false;
                                if (p82_detail::runDotOrAndIndexedSelectPass(arm, stats, uid)) c = true;
                                if (p82_detail::runPriorityTreePass(arm, stats, uid)) c = true;
                                if (p82_detail::runAffineCrossbar3Pass(arm, stats, uid)) c = true;
                                if (p15_detail::runP15PrePasses(arm, stats, uid, /*allowDeclSweep=*/true)) c = true;
                                if (p13_detail::runP13NodePasses(arm, stats, uid)) c = true;
                                if (p9_detail::runP9Passes(arm, stats, uid, true, bytePools)) c = true;
                                if (p11_detail::runP11Passes(arm, stats, uid, /*isSharedHelper=*/true)) c = true;
                                if (p12_detail::runP12Passes(arm, stats, uid, true, bytePools)) c = true;
                                if (p15_detail::runP15PostPasses(arm, stats, uid, /*allowDeclSweep=*/true)) c = true;
                                if (p8_detail::runAffinePredicateVecPass(arm, stats, uid)) c = true;
                                if (p8_detail::runShiftFreePredicatePass(arm, stats, uid)) c = true;
                                if (p8_detail::runSparseStructuredWritePass(arm, stats, uid)) c = true;
                                if (w16_detail::runW16GuardedConePasses(arm, stats, uid)) c = true;
                                return c;
                            })) {
                            touched = true;
                        }
                    }
                    auto sub = p8_detail::splitTopLevelStatements(st.code);
                    if (sub.size() < 2) continue;
                    bool subTouched = false;
                    if (p82_detail::runDotOrAndIndexedSelectPass(sub, stats, uid)) subTouched = true;
                    if (p82_detail::runPriorityTreePass(sub, stats, uid)) subTouched = true;
                    if (p82_detail::runAffineCrossbar3Pass(sub, stats, uid)) subTouched = true;
                    if (p15_detail::runP15PrePasses(sub, stats, uid, /*allowDeclSweep=*/true)) subTouched = true;
                    if (p13_detail::runP13NodePasses(sub, stats, uid)) subTouched = true;
                    if (p9_detail::runP9Passes(sub, stats, uid, true, bytePools)) subTouched = true;
                    if (p11_detail::runP11Passes(sub, stats, uid, /*isSharedHelper=*/true)) subTouched = true;
                    if (p12_detail::runP12Passes(sub, stats, uid, true, bytePools)) subTouched = true;
                    if (p15_detail::runP15PostPasses(sub, stats, uid, /*allowDeclSweep=*/true)) subTouched = true;
                    if (p8_detail::runAffinePredicateVecPass(sub, stats, uid)) subTouched = true;
                    if (p8_detail::runShiftFreePredicatePass(sub, stats, uid)) subTouched = true;
                    if (p8_detail::runSparseStructuredWritePass(sub, stats, uid)) subTouched = true;
                    if (w16_detail::runW16GuardedConePasses(sub, stats, uid)) subTouched = true;
                    if (subTouched) {
                        st.code = p8_detail::joinStatements(sub);
                        touched = true;
                    }
                }
            }
            if (touched) ++stats.functionsTouched;
            return;
        }

        bool hasLargeStmt = false;
        if (fn.statements.size() < 16) {
            const std::size_t minLarge =
                core::generationFlag("progsynth-w16-guarded-cone", true)
                    ? 256U
                    : (fn.name.starts_with("p_compute_batch_") ? 384U : 1024U);
            for (const auto& st : fn.statements) {
                if (st.code.size() >= minLarge) { hasLargeStmt = true; break; }
            }
            if (!hasLargeStmt) return;
        }

        // Phase-8 Wave 8.2: Certified Behavioral Synthesis passes run FIRST on original node/batch statements
        // (P82E-1 Dot-OR / One-Hot Indexed-Select, P82E-2 Priority-Tree, P8E-4a Affine 3B Crossbar)!
        if (p82_detail::runP82NodePasses(fn.statements, stats, uid)) touched = true;

        if (fn.statements.size() >= 16) {
            if (runRowOrPass(fn.statements, stats, uid)) touched = true;
            if (runStateSnapshotPass(fn.statements, uid)) {
                touched = true;
                // P10E-2: Re-run ContigMaskDotOr after snapshot coalescing so `grh_ps_snap_*` selectors
                // (e.g. `8T #25 compute_node_62685` & `64T #14 42207_segment_0`) match!
                if (p82_detail::runDotOrAndIndexedSelectPass(fn.statements, stats, uid)) touched = true;
            }
            if (runArrayCopyPass(fn.statements, stats)) touched = true;
            if (runMaskedWritePass(fn.statements, stats)) touched = true;
            if (runMaskedOrPairPass(fn.statements, stats)) touched = true;
            if (runGuardedStridedWritePass(fn.statements, stats)) touched = true;
            if (runSat2UpdatePass(fn.statements, stats)) touched = true;
            if (runPrio3GatePass(fn.statements, stats)) touched = true;
            if (runPack56Pass(fn.statements, stats, uid)) touched = true;
            if (p13_detail::runPack56DirectDpiElimPass(fn.statements, stats)) touched = true;
        }
        // Phase-9/10/13: For `p_compute_batch_*`, descend into each `if ((pendingByte & K) != 0) { ... }`
        // sub-node arm (carrying ~51% of all XiangShan compute!) and run P82 + P13 + P9 + P10 + P8 passes per arm!
        if (fn.name.starts_with("p_compute_batch_")) {
            for (auto& st : fn.statements) {
                if (st.code.size() < 384 || st.code.find("if ((pendingByte & ") == std::string::npos)
                    continue;
                if (p9_detail::optimizePendingByteArms(st.code, [&](std::vector<emit::ModelStatement>& arm) {
                        bool c = false;
                        if (p82_detail::runDotOrAndIndexedSelectPass(arm, stats, uid)) c = true;
                        if (p82_detail::runPriorityTreePass(arm, stats, uid)) c = true;
                        if (p82_detail::runAffineCrossbar3Pass(arm, stats, uid)) c = true;
                        if (runMaskedWritePass(arm, stats)) c = true;
                        if (p15_detail::runP15PrePasses(arm, stats, uid, /*allowDeclSweep=*/true)) c = true;
                        if (p13_detail::runP13NodePasses(arm, stats, uid)) c = true;
                        if (p9_detail::runVectorPublishPass(arm, stats, uid, false, bytePools)) c = true;
                        if (p9_detail::runSparseGatedGuardSkipPass(arm, stats, uid)) c = true;
                        if (p9_detail::runWideZeroFillPass(arm, stats, uid)) c = true;
                        if (p9_detail::runSparseCounterBank64Pass(arm, stats, uid)) c = true;
                        if (p9_detail::runSparseWriteBankPass(arm, stats, uid)) c = true;
                        if (p10_detail::runP10Passes(arm, stats, uid)) c = true;
                        if (p11_detail::runWideVectorPublishPass(arm, stats, uid, /*isSharedHelper=*/false)) c = true;
                        if (p12_detail::runBulkFusePass(arm, stats, uid, false, bytePools)) c = true;
                        if (p12_detail::runBitIntBytePublishPass(arm, stats, uid)) c = true;
                        if (runWideBitPackPass(arm, stats)) c = true;
                        if (p15_detail::runP15PostPasses(arm, stats, uid, /*allowDeclSweep=*/true)) c = true;
                        if (runArrayRevCopyPass(arm, stats)) c = true;
                        if (p8_detail::runAffinePredicateVecPass(arm, stats, uid)) c = true;
                        if (p8_detail::runShiftFreePredicatePass(arm, stats, uid)) c = true;
                        if (p8_detail::runSparseStructuredWritePass(arm, stats, uid)) c = true;
                        if (w16_detail::runW16GuardedConePasses(arm, stats, uid)) c = true;
                        if (p15_detail::descendGuardedSubBlocks(arm, stats,
                                [&](std::vector<emit::ModelStatement>& inner,
                                    const std::unordered_set<std::string>& liveOutside) {
                                    bool ic = false;
                                    if (p15_detail::runP15PrePasses(inner, stats, uid, /*allowDeclSweep=*/false, &liveOutside, bytePools)) ic = true;
                                    if (p9_detail::runVectorPublishPass(inner, stats, uid, false, bytePools)) ic = true;
                                    if (p11_detail::runWideVectorPublishPass(inner, stats, uid, /*isSharedHelper=*/false)) ic = true;
                                    if (p12_detail::runBulkFusePass(inner, stats, uid, false, bytePools)) ic = true;
                                    return ic;
                                })) {
                            c = true;
                        }
                        return c;
                    })) {
                    touched = true;
                }
            }
        }
        // Phase-15 Wave 15B Pre-P13 (`P15E-4` Tiled Wide-Byte Copy, `P15E-3b` Record Byte-DAG SLP,
        // `P15E-1` PLA/Multi-Slice Word Decode, `P15E-2a` Array Priority-Mux Proj, `P15E-2b` Scalar Prio Balance)
        if (p15_detail::runP15PrePasses(fn.statements, stats, uid, /*allowDeclSweep=*/true, nullptr, bytePools)) touched = true;
        // Phase-13 Wave 13 (`P13E-3a` Decode Multi-Mask Unpack, `P13E-2` CAM Mode A/B, `P13E-4a` Frame Dot-OR; default ON)
        if (p13_detail::runP13NodePasses(fn.statements, stats, uid)) touched = true;
        // Phase-9 Wave 9: Vectorized Contiguous Publish, Sparse Broadcast Guard-Skip, Wide Zero-Fill, Sparse Counter Banks!
        if (p9_detail::runP9Passes(fn.statements, stats, uid, false, bytePools)) touched = true;
        // Phase-10 Wave 10: BitInt Dynamic 1-Bit Limb Extract, Zero-Copy std::array Bypass, Compact AVX2 Sat2 Bank!
        if (p10_detail::runP10Passes(fn.statements, stats, uid)) touched = true;
        // Phase-11 Wave 11: Branch-Free Multi-Byte (u16/u32/u64) AVX2 Vector Publish!
        if (p11_detail::runP11Passes(fn.statements, stats, uid, /*isSharedHelper=*/false)) touched = true;
        // Phase-12 Wave 12: Fused `grh_bulk_values` AVX2 Compute-and-Publish + Strided BitInt Byte Publish!
        if (p12_detail::runP12Passes(fn.statements, stats, uid, false, bytePools)) touched = true;
        if (runMemcpyLoopPass(fn.statements, stats)) touched = true;
        if (runWideBitPackPass(fn.statements, stats)) touched = true;
        if (p15_detail::runP15PostPasses(fn.statements, stats, uid, /*allowDeclSweep=*/true)) touched = true;
        if (runArrayRevCopyPass(fn.statements, stats)) touched = true;
        // Phase-8 Wave 8.1: P8E-1b (inline AVX2 affine byte-OR) -> P8E-1a (shift-free predicate) -> P8E-2 (sparse writes)
        if (p8_detail::runAffinePredicateVecPass(fn.statements, stats, uid)) touched = true;
        if (p8_detail::runShiftFreePredicatePass(fn.statements, stats, uid)) touched = true;
        if (p8_detail::runSparseStructuredWritePass(fn.statements, stats, uid)) touched = true;
        // Wave 16 Tier 1B-M2 (`-gen-progsynth-w16-guarded-cone`, default ON): Multi-Output Guarded Cones,
        // High-Fanout `change_bit` Publish Guards, and Same-Predicate `grh_sh_out_` / `if` Fusion!
        if (w16_detail::runW16GuardedConePasses(fn.statements, stats, uid)) touched = true;
        // Phase-15 Wave 15B (`P15E-3a`): Descend into top-level pure `if (cond) { ... }` guarded blocks!
        if (p15_detail::descendGuardedSubBlocks(fn.statements, stats,
                [&](std::vector<emit::ModelStatement>& inner,
                    const std::unordered_set<std::string>& liveOutside) {
                    bool ic = false;
                    if (runMaskedWritePass(inner, stats)) ic = true;
                    if (p15_detail::runP15PrePasses(inner, stats, uid, /*allowDeclSweep=*/false, &liveOutside, bytePools)) ic = true;
                    if (p9_detail::runVectorPublishPass(inner, stats, uid, false, bytePools)) ic = true;
                    if (p11_detail::runWideVectorPublishPass(inner, stats, uid, /*isSharedHelper=*/false)) ic = true;
                    if (p12_detail::runBulkFusePass(inner, stats, uid, false, bytePools)) ic = true;
                    return ic;
                })) {
            touched = true;
        }
        if (touched) ++stats.functionsTouched;
    };

    const auto workers = std::min(functions.size(), std::max<std::size_t>(1, threads));
    std::vector<ArrayLoopOptStats> totals(workers);
    std::atomic<std::size_t> next{0};
    simplify::parallelFor(workers, workers, [&](std::size_t worker) {
        ArrayLoopOptStats local;
        for (;;) {
            const auto i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= functions.size()) break;
            optimize(functions[i], local);
        }
        totals[worker] = local;
    });
    for (const auto& part : totals) {
        stats.functionsTouched += part.functionsTouched;
        stats.rowOrRuns += part.rowOrRuns;
        stats.rowOrRows += part.rowOrRows;
        stats.maskedZeroRuns += part.maskedZeroRuns;
        stats.maskedZeroElems += part.maskedZeroElems;
        stats.maskedCopyRuns += part.maskedCopyRuns;
        stats.maskedCopyElems += part.maskedCopyElems;
        stats.maskedMod8Runs += part.maskedMod8Runs;
        stats.maskedMod8Elems += part.maskedMod8Elems;
        stats.maskedOrPairRuns += part.maskedOrPairRuns;
        stats.maskedOrPairElems += part.maskedOrPairElems;
        stats.guardedZeroKRuns += part.guardedZeroKRuns;
        stats.guardedZeroKBlocks += part.guardedZeroKBlocks;
        stats.guardedCopyKRuns += part.guardedCopyKRuns;
        stats.guardedCopyKBlocks += part.guardedCopyKBlocks;
        stats.pack56Tables += part.pack56Tables;
        stats.pack56Entries += part.pack56Entries;
        stats.memcpyLoops += part.memcpyLoops;
        stats.memcpyLoopElems += part.memcpyLoopElems;
        stats.arrayCopyRuns += part.arrayCopyRuns;
        stats.arrayCopyElems += part.arrayCopyElems;
        stats.sat2Runs += part.sat2Runs;
        stats.sat2Elems += part.sat2Elems;
        stats.prio3Runs += part.prio3Runs;
        stats.prio3Tuples += part.prio3Tuples;
        stats.bitPackRuns += part.bitPackRuns;
        stats.bitPackWords += part.bitPackWords;
        stats.revCopyRuns += part.revCopyRuns;
        stats.revCopyElems += part.revCopyElems;
        stats.p8VecNzRuns += part.p8VecNzRuns;
        stats.p8VecNzLanes += part.p8VecNzLanes;
        stats.p8PredSingle += part.p8PredSingle;
        stats.p8PredWide += part.p8PredWide;
        stats.p8PredTerms += part.p8PredTerms;
        stats.p8SparseWriteLoops += part.p8SparseWriteLoops;
        stats.p8SparseWriteGroups += part.p8SparseWriteGroups;
        stats.p8GuardHoistGroups += part.p8GuardHoistGroups;
        stats.p8GuardHoistWrites += part.p8GuardHoistWrites;
        stats.p8SharedMaskHoisted += part.p8SharedMaskHoisted;
        stats.p82RawDotOrs += part.p82RawDotOrs;
        stats.p82OneHotIndexed += part.p82OneHotIndexed;
        stats.p82ContigDotOrs += part.p82ContigDotOrs;
        stats.p82DotOrTerms += part.p82DotOrTerms;
        stats.p82PrioTrees += part.p82PrioTrees;
        stats.p82PrioLanes += part.p82PrioLanes;
        stats.p82CrossbarLoops += part.p82CrossbarLoops;
        stats.p82CrossbarGroups += part.p82CrossbarGroups;
        stats.p9VecPubRuns += part.p9VecPubRuns;
        stats.p9VecPubElems += part.p9VecPubElems;
        stats.p9GuardSkipRuns += part.p9GuardSkipRuns;
        stats.p9GuardSkipBranches += part.p9GuardSkipBranches;
        stats.p9WideZeroFills += part.p9WideZeroFills;
        stats.p9CounterBanks += part.p9CounterBanks;
        stats.p9CounterEntries += part.p9CounterEntries;
        stats.p10BitIntExtracts += part.p10BitIntExtracts;
        stats.p10ArrayBypasses += part.p10ArrayBypasses;
        stats.p10Sat2Banks += part.p10Sat2Banks;
        stats.p10Sat2Entries += part.p10Sat2Entries;
        stats.p11WideVecPubRuns += part.p11WideVecPubRuns;
        stats.p11WideVecPubElems += part.p11WideVecPubElems;
        stats.p12BulkFuseRuns += part.p12BulkFuseRuns;
        stats.p12BulkFuseElems += part.p12BulkFuseElems;
        stats.p12BitIntBytePubRuns += part.p12BitIntBytePubRuns;
        stats.p12BitIntBytePubElems += part.p12BitIntBytePubElems;
        stats.p13Pack72Tables += part.p13Pack72Tables;
        stats.p13Pack72Records += part.p13Pack72Records;
        stats.p13Pack56DirectDpi += part.p13Pack56DirectDpi;
        stats.p13DecodeUnpackRuns += part.p13DecodeUnpackRuns;
        stats.p13DecodeUnpackLanes += part.p13DecodeUnpackLanes;
        stats.p13CamModeAGroups += part.p13CamModeAGroups;
        stats.p13CamModeAQueries += part.p13CamModeAQueries;
        stats.p13CamModeBRuns += part.p13CamModeBRuns;
        stats.p13CamModeBLanes += part.p13CamModeBLanes;
        stats.p13FrameDotOrTrees += part.p13FrameDotOrTrees;
        stats.p13FrameDotOrTerms += part.p13FrameDotOrTerms;
        stats.p15PlaDecodeRuns += part.p15PlaDecodeRuns;
        stats.p15PlaDecodeLanes += part.p15PlaDecodeLanes;
        stats.p15ArrayMuxChains += part.p15ArrayMuxChains;
        stats.p15ArrayMuxArraysElim += part.p15ArrayMuxArraysElim;
        stats.p15ScalarPrioTrees += part.p15ScalarPrioTrees;
        stats.p15ScalarPrioStages += part.p15ScalarPrioStages;
        stats.p15PiecewisePackRuns += part.p15PiecewisePackRuns;
        stats.p15PiecewisePackWords += part.p15PiecewisePackWords;
        stats.p15GuardedSubBlocks += part.p15GuardedSubBlocks;
        stats.p15RecordSlpBatches += part.p15RecordSlpBatches;
        stats.p15RecordSlpInstances += part.p15RecordSlpInstances;
        stats.p15TiledByteCopyRuns += part.p15TiledByteCopyRuns;
        stats.p15TiledByteCopyElems += part.p15TiledByteCopyElems;
        stats.w16GuardedCones += part.w16GuardedCones;
        stats.w16GuardedMode1A += part.w16GuardedMode1A;
        stats.w16GuardedMode1B += part.w16GuardedMode1B;
        stats.w16GuardedOutputs += part.w16GuardedOutputs;
        stats.w16GuardedMffcStmts += part.w16GuardedMffcStmts;
        stats.w16FanoutGuards += part.w16FanoutGuards;
        stats.w16FanoutOrBytes += part.w16FanoutOrBytes;
        stats.w16ShannonFusions += part.w16ShannonFusions;
        stats.w16ShannonBlocksFused += part.w16ShannonBlocksFused;
        stats.w16IfFusions += part.w16IfFusions;
        stats.w16IfBlocksFused += part.w16IfBlocksFused;
    }

    if (core::generationFlag("progsynth-array-loop-stats", false) ||
        core::generationFlag("progsynth-p8-stats", false) ||
        core::generationFlag("progsynth-p15-stats", false)) {
        std::fprintf(stderr,
            "[progsynth-array-loop] fns=%zu rowOr=%zu(%zu rows) mZero=%zu(%zu) mCopy=%zu(%zu) "
            "mMod8=%zu(%zu) mOrPair=%zu(%zu) gZeroK=%zu(%zu) gCopyK=%zu(%zu) pack56=%zu(%zu) "
            "mcpyLoop=%zu(%zu) arrCopy=%zu(%zu) sat2=%zu(%zu) prio3=%zu(%zu) bitPack=%zu(%zu w) revCopy=%zu(%zu) "
            "| P8E: vecNz=%zu(%zu lanes) predS=%zu predW=%zu(%zu terms) spW=%zu(%zu grps) hoistW=%zu(%zu wrs) smHoist=%zu "
            "| P82E: rawDot=%zu ohIdx=%zu ctgDot=%zu(%zu terms) prio=%zu(%zu lanes) xb3=%zu(%zu grps) "
            "| P9E: vecPub=%zu(%zu) gSkip=%zu(%zu) zeroFill=%zu cntBank=%zu(%zu) "
            "| P10E: biExt=%zu arrByp=%zu sat2B=%zu(%zu) "
            "| P11E: wVecPub=%zu(%zu) "
            "| P12E: bulkFuse=%zu(%zu) biBytePub=%zu(%zu) "
            "| P13E: pack72=%zu(%zu) pack56Dpi=%zu decUnp=%zu(%zu) camA=%zu(%zu q) camB=%zu(%zu) fDot=%zu(%zu) "
            "| P15E: plaDec=%zu(%zu) arrMux=%zu(%zu arrs) sPrio=%zu(%zu stg) pwPack=%zu(%zu w) gSub=%zu recSlp=%zu(%zu) tileCp=%zu(%zu)"
            " | W16M2: cones=%zu(1A=%zu,1B=%zu,%zu out,%zu mffc) fanG=%zu(%zu orB) shFuse=%zu(%zu blk) ifFuse=%zu(%zu blk)\n",
            stats.functionsTouched,
            stats.rowOrRuns, stats.rowOrRows,
            stats.maskedZeroRuns, stats.maskedZeroElems,
            stats.maskedCopyRuns, stats.maskedCopyElems,
            stats.maskedMod8Runs, stats.maskedMod8Elems,
            stats.maskedOrPairRuns, stats.maskedOrPairElems,
            stats.guardedZeroKRuns, stats.guardedZeroKBlocks,
            stats.guardedCopyKRuns, stats.guardedCopyKBlocks,
            stats.pack56Tables, stats.pack56Entries,
            stats.memcpyLoops, stats.memcpyLoopElems,
            stats.arrayCopyRuns, stats.arrayCopyElems,
            stats.sat2Runs, stats.sat2Elems,
            stats.prio3Runs, stats.prio3Tuples,
            stats.bitPackRuns, stats.bitPackWords,
            stats.revCopyRuns, stats.revCopyElems,
            stats.p8VecNzRuns, stats.p8VecNzLanes,
            stats.p8PredSingle, stats.p8PredWide, stats.p8PredTerms,
            stats.p8SparseWriteLoops, stats.p8SparseWriteGroups,
            stats.p8GuardHoistGroups, stats.p8GuardHoistWrites,
            stats.p8SharedMaskHoisted,
            stats.p82RawDotOrs, stats.p82OneHotIndexed, stats.p82ContigDotOrs, stats.p82DotOrTerms,
            stats.p82PrioTrees, stats.p82PrioLanes,
            stats.p82CrossbarLoops, stats.p82CrossbarGroups,
            stats.p9VecPubRuns, stats.p9VecPubElems,
            stats.p9GuardSkipRuns, stats.p9GuardSkipBranches,
            stats.p9WideZeroFills,
            stats.p9CounterBanks, stats.p9CounterEntries,
            stats.p10BitIntExtracts, stats.p10ArrayBypasses,
            stats.p10Sat2Banks, stats.p10Sat2Entries,
            stats.p11WideVecPubRuns, stats.p11WideVecPubElems,
            stats.p12BulkFuseRuns, stats.p12BulkFuseElems,
            stats.p12BitIntBytePubRuns, stats.p12BitIntBytePubElems,
            stats.p13Pack72Tables, stats.p13Pack72Records, stats.p13Pack56DirectDpi,
            stats.p13DecodeUnpackRuns, stats.p13DecodeUnpackLanes,
            stats.p13CamModeAGroups, stats.p13CamModeAQueries,
            stats.p13CamModeBRuns, stats.p13CamModeBLanes,
            stats.p13FrameDotOrTrees, stats.p13FrameDotOrTerms,
            stats.p15PlaDecodeRuns, stats.p15PlaDecodeLanes,
            stats.p15ArrayMuxChains, stats.p15ArrayMuxArraysElim,
            stats.p15ScalarPrioTrees, stats.p15ScalarPrioStages,
            stats.p15PiecewisePackRuns, stats.p15PiecewisePackWords,
            stats.p15GuardedSubBlocks,
            stats.p15RecordSlpBatches, stats.p15RecordSlpInstances,
            stats.p15TiledByteCopyRuns, stats.p15TiledByteCopyElems,
            stats.w16GuardedCones, stats.w16GuardedMode1A, stats.w16GuardedMode1B,
            stats.w16GuardedOutputs, stats.w16GuardedMffcStmts,
            stats.w16FanoutGuards, stats.w16FanoutOrBytes,
            stats.w16ShannonFusions, stats.w16ShannonBlocksFused,
            stats.w16IfFusions, stats.w16IfBlocksFused);
    }
    return stats;
}

} // namespace wolvrix::lib::transform::progsynth
