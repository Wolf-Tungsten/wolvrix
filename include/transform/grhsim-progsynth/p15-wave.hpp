#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P15_WAVE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P15_WAVE_HPP

#include "core/generation_options.hpp"
#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/p8-wave1.hpp"
#include "transform/grhsim-progsynth/p8-wave2.hpp"
#include "transform/grhsim-progsynth/p13-wave.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::progsynth::p15_detail {

using p8_detail::isIdentChar;
using p8_detail::parseUintLit;
using p8_detail::replaceWholeToken;
using p8_detail::splitLinesTrimmed;
using p8_detail::splitTopLevelStatements;
using p8_detail::joinStatements;
using p8_detail::stripOuterParens;
using p8_detail::trimSv;
using p8_detail::unwrapStaticCast;
using p82_detail::computeBraceDepths;
using p82_detail::isValidIdentSv;
using p82_detail::parseSimpleAssign;
using p82_detail::sweepDeadDecls;
using p13_detail::IndexedArrayRef;
using p13_detail::P13WriteIndex;
using p13_detail::UnpackEffect;
using p13_detail::countAllIdentsP13;
using p13_detail::mergeStmtOrigins;
using p13_detail::parseChangeBitByteExpr;
using p13_detail::parseP13ArrayRef;

// Sweep dead `std::array<...>` and scalar `std::uint*_t` declarations in `stmts`.
inline void sweepDeadLocalDecls(std::vector<emit::ModelStatement>& stmts,
                                const std::unordered_set<std::string>& candidates) {
    if (candidates.empty()) return;
    const auto liveCounts = countAllIdentsP13(stmts);
    std::unordered_set<std::string> trulyDead;
    for (const auto& v : candidates) {
        const auto it = liveCounts.find(v);
        if (it != liveCounts.end() && it->second == 1U) {
            trulyDead.insert(v);
        }
    }
    if (trulyDead.empty()) return;

    for (auto& st : stmts) {
        if (st.code.empty()) continue;
        if (st.code.find("std::uint") == std::string::npos &&
            st.code.find("std::array<") == std::string::npos &&
            st.code.find("bool ") == std::string::npos)
            continue;

        const auto lines = splitLinesTrimmed(st.code);
        bool dropAny = false;
        auto isDeadDeclLine = [&](std::string_view ln) -> bool {
            if (!ln.ends_with("{};")) return false;
            auto body = trimSv(ln.substr(0, ln.size() - 3));
            const auto sp = body.rfind(' ');
            if (sp == std::string_view::npos) return false;
            const auto ty = trimSv(body.substr(0, sp));
            const auto var = trimSv(body.substr(sp + 1));
            if (!isValidIdentSv(var)) return false;
            if (!(ty.starts_with("std::uint") || ty.starts_with("std::array<"))) return false;
            return trulyDead.contains(std::string(var));
        };
        for (const auto ln : lines) {
            if (isDeadDeclLine(ln)) { dropAny = true; break; }
        }
        if (!dropAny) continue;

        std::string rebuilt;
        rebuilt.reserve(st.code.size());
        for (const auto ln : lines) {
            if (isDeadDeclLine(ln)) continue;
            rebuilt.append(ln);
            rebuilt.push_back('\n');
        }
        st.code = std::move(rebuilt);
        if (st.code.empty()) st.origin.reset();
    }
    std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
}

inline std::string_view unwrapUintCast(std::string_view sv) {
    sv = stripOuterParens(sv);
    while (sv.starts_with("static_cast<") && sv.back() == ')') {
        const auto gt = sv.find(">(");
        if (gt == std::string_view::npos) break;
        const auto ty = trimSv(sv.substr(12, gt - 12));
        if (ty != "std::uint8_t" && ty != "uint8_t" &&
            ty != "std::uint16_t" && ty != "uint16_t" &&
            ty != "std::uint32_t" && ty != "uint32_t" &&
            ty != "std::uint64_t" && ty != "uint64_t") {
            break;
        }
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

inline std::string_view unwrapExactTypeCast(std::string_view sv, std::string_view expectedTy) {
    sv = stripOuterParens(sv);
    while (sv.starts_with("static_cast<") && sv.back() == ')') {
        const auto gt = sv.find(">(");
        if (gt == std::string_view::npos) break;
        const auto ty = trimSv(sv.substr(12, gt - 12));
        if (ty != expectedTy) break;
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

// Collect all `grh_*` identifiers appearing in `stmts` outside `[skipLo .. skipHi]`,
// ignoring pure empty local declarations (`<type> <var>{};`).
inline std::unordered_set<std::string> collectLiveVarsOutsideRange(
    const std::vector<emit::ModelStatement>& stmts,
    std::size_t skipLo,
    std::size_t skipHi) {
    std::unordered_set<std::string> out;
    auto isEmptyLocalDeclLine = [](std::string_view ln) -> bool {
        if (!ln.ends_with("{};")) return false;
        const auto body = trimSv(ln.substr(0, ln.size() - 3));
        const auto sp = body.rfind(' ');
        if (sp == std::string_view::npos) return false;
        const auto ty = trimSv(body.substr(0, sp));
        const auto var = trimSv(body.substr(sp + 1));
        if (!isValidIdentSv(var)) return false;
        return ty.starts_with("std::uint") || ty == "bool" ||
               ty.starts_with("std::array<") || ty.starts_with("unsigned _BitInt(");
    };
    for (std::size_t s = 0; s < stmts.size(); ++s) {
        if (s >= skipLo && s <= skipHi) continue;
        for (const auto ln : splitLinesTrimmed(stmts[s].code)) {
            if (isEmptyLocalDeclLine(ln)) continue;
            std::size_t p = 0;
            while (p < ln.size()) {
                const char c = ln[p];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                    const std::size_t st = p++;
                    while (p < ln.size() && isIdentChar(ln[p])) ++p;
                    const auto tok = ln.substr(st, p - st);
                    if (tok.starts_with("grh_")) out.emplace(tok);
                } else {
                    ++p;
                }
            }
        }
    }
    return out;
}

// Find top-level binary separator `sep` (outside parentheses/brackets/angles).
// Take CARE not to match `||` when searching for ` | `, or `&&` for ` & `, etc.
inline std::size_t findTopLevelSep(std::string_view sv, std::string_view sep, bool fromRight = false) {
    int paren = 0, brack = 0, angle = 0;
    std::size_t found = std::string_view::npos;
    for (std::size_t i = 0; i + sep.size() <= sv.size(); ++i) {
        const char c = sv[i];
        if (c == '(') ++paren;
        else if (c == ')') --paren;
        else if (c == '[') ++brack;
        else if (c == ']') --brack;
        else if (c == '<' && i >= 11 && sv.substr(i - 11, 12) == "static_cast<") {
            ++angle;
        } else if (c == '>' && angle > 0) {
            --angle;
        } else if (paren == 0 && brack == 0 && angle == 0) {
            if (sv.substr(i, sep.size()) == sep) {
                if (!fromRight) return i;
                found = i;
            }
        }
    }
    return found;
}

inline std::vector<std::string_view> splitTopLevelSepList(std::string_view sv, std::string_view sep) {
    std::vector<std::string_view> parts;
    while (true) {
        const auto pos = findTopLevelSep(sv, sep, /*fromRight=*/false);
        if (pos == std::string_view::npos) {
            parts.push_back(trimSv(sv));
            break;
        }
        parts.push_back(trimSv(sv.substr(0, pos)));
        sv = sv.substr(pos + sep.size());
    }
    return parts;
}

// =============================================================================
// ENGINE 1 (P15E-1): AVX2 Bit-Plane PLA / Multi-Slice Word Decoder &
//                    Diff-Gated Activity-Mask Coalescer
//   Generalizes P13E-3a (`decUnp`) to synthesize maximal contiguous `uint8_t`
//   output runs `dst[base .. base + N)` (`N >= 12`) whose values are arbitrary
//   pure bit-level functions of a 32-bit input word `W`:
//     - Positive/inverted single-bit & multi-bit slices `((W >> s) & mask) ^ xor`
//     - Packed conjunctive PLA minterms `(a | (b << 1) | (c << 2)) == 0x7` -> `((W & M) == P)`
//     - Disjunctive PLA OR-planes `m_0 | m_1 | ... | m_{R-1}` (`R <= 16` cubes)
//     - Intermediate helper `grh_l_*` / `const auto grh_load_*` SSA chains &
//       reloads of earlier published `dst[idx]` slots!
//   Evaluates 32 lanes at a time in pure-VEX AVX2 (`0` EVEX, `0` %zmm) and gates
//   BOTH the 32B memory store AND all coalesced `scalarActivityMask` / `Sync::orByte`
//   updates behind `if (dm != 0U)` with exact `0..255` non-canonical `vo` guard!
// =============================================================================

struct PlaCube {
    std::uint32_t mask = 0; // 0 => tautology True when pat == 0
    std::uint32_t pat = 0;

    bool operator==(const PlaCube& o) const noexcept { return mask == o.mask && pat == o.pat; }
};

struct BoolSop {
    static constexpr std::size_t kMaxCubes = 16U;
    std::vector<PlaCube> cubes; // empty => constant False; `{0,0}` => constant True

    static BoolSop makeFalse() { return BoolSop{}; }
    static BoolSop makeTrue() {
        BoolSop r;
        r.cubes.push_back(PlaCube{0U, 0U});
        return r;
    }
    static BoolSop makeBit(unsigned bit, bool val = true) {
        BoolSop r;
        const std::uint32_t m = (1U << bit);
        r.cubes.push_back(PlaCube{m, val ? m : 0U});
        return r;
    }

    bool isFalse() const noexcept { return cubes.empty(); }
    bool isTrue() const noexcept { return cubes.size() == 1U && cubes[0].mask == 0U && cubes[0].pat == 0U; }

    static std::optional<BoolSop> makeOr(const BoolSop& a, const BoolSop& b) {
        if (a.isFalse()) return b;
        if (b.isFalse()) return a;
        if (a.isTrue() || b.isTrue()) return makeTrue();
        BoolSop out = a;
        for (const auto& cb : b.cubes) {
            // Check absorption / complement merge (`(M, P)` + `(M, P ^ (1<<k))` -> `(M & ~(1<<k), P & ~(1<<k))`)
            bool absorbed = false;
            for (auto& ex : out.cubes) {
                if ((ex.mask & cb.mask) == ex.mask && (cb.pat & ex.mask) == ex.pat) {
                    absorbed = true; // `ex` is more general than `cb`
                    break;
                }
                if ((cb.mask & ex.mask) == cb.mask && (ex.pat & cb.mask) == cb.pat) {
                    ex = cb; // `cb` is more general than `ex`
                    absorbed = true;
                    break;
                }
                if (ex.mask == cb.mask) {
                    const std::uint32_t diff = ex.pat ^ cb.pat;
                    if (diff != 0U && (diff & (diff - 1U)) == 0U) {
                        ex.mask &= ~diff;
                        ex.pat &= ~diff;
                        if (ex.mask == 0U) return makeTrue();
                        absorbed = true;
                        break;
                    }
                }
            }
            if (!absorbed) {
                if (out.cubes.size() >= kMaxCubes) return std::nullopt;
                out.cubes.push_back(cb);
            }
        }
        return out;
    }

    static std::optional<BoolSop> makeAnd(const BoolSop& a, const BoolSop& b) {
        if (a.isFalse() || b.isFalse()) return makeFalse();
        if (a.isTrue()) return b;
        if (b.isTrue()) return a;
        BoolSop out;
        for (const auto& ca : a.cubes) {
            for (const auto& cb : b.cubes) {
                const std::uint32_t common = ca.mask & cb.mask;
                if (((ca.pat ^ cb.pat) & common) != 0U) continue; // contradictory cube
                const PlaCube merged{ca.mask | cb.mask, ca.pat | cb.pat};
                auto next = makeOr(out, BoolSop{{merged}});
                if (!next) return std::nullopt;
                out = std::move(*next);
            }
        }
        return out;
    }

    static std::optional<BoolSop> makeNot(const BoolSop& a) {
        if (a.isFalse()) return makeTrue();
        if (a.isTrue()) return makeFalse();
        // De Morgan: NOT(OR_i C_i) = AND_i NOT(C_i)
        BoolSop acc = makeTrue();
        for (const auto& c : a.cubes) {
            // NOT(mask, pat) = OR over each set bit `b` in `mask` of `(1<<b, (~pat) & (1<<b))`
            BoolSop negCube;
            std::uint32_t m = c.mask;
            while (m != 0U) {
                const std::uint32_t lsb = m & (~m + 1U);
                m ^= lsb;
                if (negCube.cubes.size() >= kMaxCubes) return std::nullopt;
                negCube.cubes.push_back(PlaCube{lsb, (~c.pat) & lsb});
            }
            auto next = makeAnd(acc, negCube);
            if (!next) return std::nullopt;
            acc = std::move(*next);
        }
        return acc;
    }

    static std::optional<BoolSop> makeXor(const BoolSop& a, const BoolSop& b) {
        auto na = makeNot(a);
        auto nb = makeNot(b);
        if (!na || !nb) return std::nullopt;
        auto t1 = makeAnd(a, *nb);
        auto t2 = makeAnd(*na, b);
        if (!t1 || !t2) return std::nullopt;
        return makeOr(*t1, *t2);
    }
};

struct SymVec32 {
    std::array<BoolSop, 32> bits;
    // Bit `b` in `validMask` is 1 iff `bits[b]` is proven independent of any bits >= 32 of `srcVar`.
    std::uint32_t validMask = 0xFFFFFFFFU;
    // `upperBitsZero` is true iff all bits >= 32 of the C++ integer value are proven 0.
    bool upperBitsZero = true;

    static SymVec32 makeConst(std::uint32_t c, bool hiZero = true) {
        SymVec32 v;
        v.validMask = 0xFFFFFFFFU;
        v.upperBitsZero = hiZero;
        for (unsigned b = 0; b < 32U; ++b) {
            v.bits[b] = ((c >> b) & 1U) ? BoolSop::makeTrue() : BoolSop::makeFalse();
        }
        return v;
    }

    static SymVec32 makeInputWord(bool known32Bit) {
        SymVec32 v;
        v.validMask = 0xFFFFFFFFU;
        v.upperBitsZero = known32Bit;
        for (unsigned b = 0; b < 32U; ++b) {
            v.bits[b] = BoolSop::makeBit(b, true);
        }
        return v;
    }

    void truncateToWidth(unsigned w) {
        for (unsigned b = w; b < 32U; ++b) {
            bits[b] = BoolSop::makeFalse();
            validMask |= (1U << b);
        }
        upperBitsZero = true;
    }
};

struct WeightedPlaCube {
    std::uint32_t mask = 0;
    std::uint32_t pat = 0;
    std::uint8_t weight = 1; // `1U << b` for output bit `b in 0..7`
};

// Lowered evaluation descriptor for a single `uint8_t` output lane:
//   Either:
//     - `isSlice == true`: `(((w32 >> shift) & mask) ^ xorByte)` (`0 <= shift <= 31`, `0 <= mask, xorByte <= 255`)
//     - `isSlice == false`: General 8-bit PLA SOP `OR_r (((w32 & mask_r) == pat_r) ? weight_r : 0)`!
//       (Covers 1-bit PLA SOPs with `weight=1` AND arbitrary non-contiguous multi-bit gathers/PLAs!)
struct LoweredPlaByte {
    bool isSlice = true;
    std::uint8_t shift = 0;
    std::uint8_t mask = 0;
    std::uint8_t xorByte = 0;
    std::vector<WeightedPlaCube> cubes;
};

inline std::optional<LoweredPlaByte> lowerSymVecToPlaByte(const SymVec32& sv) {
    // 1. Check if every bit `b in [0..7]` is either constant (`False`/`True`) OR a single-bit literal `{1<<srcB, pat}`
    //    aligned at a common shift `srcB == shift + b`!
    bool allConstOr1Bit = true;
    int inferredShift = -1;
    for (unsigned b = 0; b < 8U; ++b) {
        const auto& sop = sv.bits[b];
        if (sop.isFalse() || sop.isTrue()) continue;
        if (sop.cubes.size() == 1U) {
            const std::uint32_t m = sop.cubes[0].mask;
            if (m != 0U && (m & (m - 1U)) == 0U) {
                const int srcBit = __builtin_ctz(m);
                if (srcBit < static_cast<int>(b)) { allConstOr1Bit = false; break; }
                const int sh = srcBit - static_cast<int>(b);
                if (inferredShift == -1) inferredShift = sh;
                else if (inferredShift != sh) { allConstOr1Bit = false; break; }
                continue;
            }
        }
        allConstOr1Bit = false;
        break;
    }

    if (allConstOr1Bit) {
        LoweredPlaByte out;
        out.isSlice = true;
        out.shift = static_cast<std::uint8_t>(inferredShift < 0 ? 0 : inferredShift);
        out.mask = 0U;
        out.xorByte = 0U;
        for (unsigned b = 0; b < 8U; ++b) {
            const auto& sop = sv.bits[b];
            if (sop.isFalse()) {
            } else if (sop.isTrue()) {
                out.xorByte |= static_cast<std::uint8_t>(1U << b);
            } else {
                out.mask |= static_cast<std::uint8_t>(1U << b);
                if (sop.cubes[0].pat == 0U) {
                    out.xorByte |= static_cast<std::uint8_t>(1U << b);
                }
            }
        }
        return out;
    }

    // 2. General 8-bit weighted PLA SOP across all bits `b in [0..7]`!
    LoweredPlaByte out;
    out.isSlice = false;
    for (unsigned b = 0; b < 8U; ++b) {
        const std::uint8_t w = static_cast<std::uint8_t>(1U << b);
        for (const auto& c : sv.bits[b].cubes) {
            // Merge weights if identical `(mask, pat)` cube already exists for another bit!
            bool merged = false;
            for (auto& ex : out.cubes) {
                if (ex.mask == c.mask && ex.pat == c.pat) {
                    ex.weight |= w;
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                if (out.cubes.size() >= 24U) return std::nullopt;
                out.cubes.push_back(WeightedPlaCube{c.mask, c.pat, w});
            }
        }
    }
    return out;
}

struct PlaDecodeContext {
    std::string srcVar;
    std::unordered_map<std::string, SymVec32> env;
    bool srcKnown32Bit = false;

    std::optional<SymVec32> eval(std::string_view sv, int depth = 0) {
        if (depth > 48) return std::nullopt;
        sv = stripOuterParens(sv);
        if (sv.empty()) return std::nullopt;

        // Handle explicit `static_cast<T>(...)` width truncations!
        if (sv.starts_with("static_cast<") && sv.back() == ')') {
            const auto gt = sv.find(">(");
            if (gt != std::string_view::npos) {
                int p = 0;
                bool wrapsAll = true;
                for (std::size_t i = gt + 1; i + 1 < sv.size(); ++i) {
                    if (sv[i] == '(') ++p;
                    else if (sv[i] == ')') {
                        --p;
                        if (p == 0) { wrapsAll = false; break; }
                    }
                }
                if (wrapsAll) {
                    const auto ty = trimSv(sv.substr(12, gt - 12));
                    const auto inner = sv.substr(gt + 2, sv.size() - gt - 3);
                    auto v = eval(inner, depth + 1);
                    if (!v) return std::nullopt;
                    if (ty == "std::uint8_t" || ty == "uint8_t") {
                        v->truncateToWidth(8U);
                    } else if (ty == "std::uint16_t" || ty == "uint16_t") {
                        v->truncateToWidth(16U);
                    } else if (ty == "std::uint32_t" || ty == "uint32_t") {
                        v->upperBitsZero = true;
                    } else if (ty == "std::uint64_t" || ty == "uint64_t") {
                        // Widening to unsigned 64-bit preserves low 32 bits and upperBitsZero flag.
                    } else if (ty == "bool") {
                        if (v->validMask != 0xFFFFFFFFU || !v->upperBitsZero) return std::nullopt;
                        BoolSop any = BoolSop::makeFalse();
                        for (unsigned b = 0; b < 32U; ++b) {
                            auto nxt = BoolSop::makeOr(any, v->bits[b]);
                            if (!nxt) return std::nullopt;
                            any = std::move(*nxt);
                        }
                        SymVec32 bv;
                        bv.bits[0] = std::move(any);
                        bv.validMask = 0xFFFFFFFFU;
                        bv.upperBitsZero = true;
                        return bv;
                    } else {
                        // Reject signed casts (`int8_t`/`int16_t`/`int32_t`/`int64_t`) and `_BitInt`.
                        return std::nullopt;
                    }
                    return v;
                }
            }
        }

        // Binary `||`
        if (const auto pos = findTopLevelSep(sv, " || "); pos != std::string_view::npos) {
            auto l = eval(sv.substr(0, pos), depth + 1);
            auto r = eval(sv.substr(pos + 4), depth + 1);
            if (!l || !r) return std::nullopt;
            if (l->validMask != 0xFFFFFFFFU || !l->upperBitsZero ||
                r->validMask != 0xFFFFFFFFU || !r->upperBitsZero) {
                return std::nullopt;
            }
            BoolSop any = BoolSop::makeFalse();
            for (unsigned b = 0; b < 32U; ++b) {
                auto t1 = BoolSop::makeOr(any, l->bits[b]);
                if (!t1) return std::nullopt;
                auto t2 = BoolSop::makeOr(*t1, r->bits[b]);
                if (!t2) return std::nullopt;
                any = std::move(*t2);
            }
            SymVec32 out;
            out.bits[0] = std::move(any);
            out.validMask = 0xFFFFFFFFU;
            out.upperBitsZero = true;
            return out;
        }

        // Binary `|`
        if (const auto pos = findTopLevelSep(sv, " | "); pos != std::string_view::npos) {
            const auto parts = splitTopLevelSepList(sv, " | ");
            auto acc = eval(parts[0], depth + 1);
            if (!acc) return std::nullopt;
            for (std::size_t k = 1; k < parts.size(); ++k) {
                auto rhs = eval(parts[k], depth + 1);
                if (!rhs) return std::nullopt;
                std::uint32_t newValid = 0U;
                for (unsigned b = 0; b < 32U; ++b) {
                    const std::uint32_t bit = (1U << b);
                    const bool lv = (acc->validMask & bit) != 0U;
                    const bool rv = (rhs->validMask & bit) != 0U;
                    if ((lv && acc->bits[b].isTrue()) || (rv && rhs->bits[b].isTrue())) {
                        acc->bits[b] = BoolSop::makeTrue();
                        newValid |= bit;
                    } else if (lv && rv) {
                        auto m = BoolSop::makeOr(acc->bits[b], rhs->bits[b]);
                        if (!m) return std::nullopt;
                        acc->bits[b] = std::move(*m);
                        newValid |= bit;
                    } else {
                        acc->bits[b] = BoolSop::makeFalse();
                    }
                }
                acc->validMask = newValid;
                acc->upperBitsZero = acc->upperBitsZero && rhs->upperBitsZero;
            }
            return acc;
        }

        // Binary `^`
        if (const auto pos = findTopLevelSep(sv, " ^ "); pos != std::string_view::npos) {
            auto l = eval(sv.substr(0, pos), depth + 1);
            auto r = eval(sv.substr(pos + 3), depth + 1);
            if (!l || !r) return std::nullopt;
            const std::uint32_t commonValid = l->validMask & r->validMask;
            for (unsigned b = 0; b < 32U; ++b) {
                if ((commonValid >> b) & 1U) {
                    auto m = BoolSop::makeXor(l->bits[b], r->bits[b]);
                    if (!m) return std::nullopt;
                    l->bits[b] = std::move(*m);
                } else {
                    l->bits[b] = BoolSop::makeFalse();
                }
            }
            l->validMask = commonValid;
            l->upperBitsZero = l->upperBitsZero && r->upperBitsZero;
            return l;
        }

        // Binary `&`
        if (const auto pos = findTopLevelSep(sv, " & "); pos != std::string_view::npos) {
            const auto lhsSv = sv.substr(0, pos);
            const auto rhsSv = sv.substr(pos + 3);
            // Constant mask `& constMask` deterministically zeroes cleared bits (restoring their `validMask`)
            // and clears upper bits >= 32 whenever `*mLit <= 0xFFFFFFFFULL`!
            if (auto mLit = parseUintLit(stripOuterParens(rhsSv))) {
                auto l = eval(lhsSv, depth + 1);
                if (!l) return std::nullopt;
                const std::uint32_t m32 = static_cast<std::uint32_t>(*mLit & 0xFFFFFFFFULL);
                for (unsigned b = 0; b < 32U; ++b) {
                    if (((m32 >> b) & 1U) == 0U) {
                        l->bits[b] = BoolSop::makeFalse();
                        l->validMask |= (1U << b);
                    }
                }
                if ((*mLit >> 32) == 0ULL) l->upperBitsZero = true;
                return l;
            }
            auto l = eval(lhsSv, depth + 1);
            auto r = eval(rhsSv, depth + 1);
            if (!l || !r) return std::nullopt;
            std::uint32_t newValid = 0U;
            for (unsigned b = 0; b < 32U; ++b) {
                const std::uint32_t bit = (1U << b);
                const bool lv = (l->validMask & bit) != 0U;
                const bool rv = (r->validMask & bit) != 0U;
                if ((lv && l->bits[b].isFalse()) || (rv && r->bits[b].isFalse())) {
                    l->bits[b] = BoolSop::makeFalse();
                    newValid |= bit;
                } else if (lv && rv) {
                    auto m = BoolSop::makeAnd(l->bits[b], r->bits[b]);
                    if (!m) return std::nullopt;
                    l->bits[b] = std::move(*m);
                    newValid |= bit;
                } else {
                    l->bits[b] = BoolSop::makeFalse();
                }
            }
            l->validMask = newValid;
            l->upperBitsZero = l->upperBitsZero || r->upperBitsZero;
            return l;
        }

        // Equality `==` / Inequality `!=`
        for (std::string_view op : {std::string_view(" == "), std::string_view(" != ")}) {
            if (const auto pos = findTopLevelSep(sv, op); pos != std::string_view::npos) {
                const bool isNe = (op == " != ");
                auto lhsSv = stripOuterParens(sv.substr(0, pos));
                auto rhsSv = stripOuterParens(sv.substr(pos + 4));
                auto cOpt = parseUintLit(unwrapUintCast(rhsSv));
                std::optional<SymVec32> x;
                if (cOpt) {
                    x = eval(lhsSv, depth + 1);
                } else if ((cOpt = parseUintLit(unwrapUintCast(lhsSv)))) {
                    x = eval(rhsSv, depth + 1);
                }
                if (!cOpt || !x) return std::nullopt;
                // Comparisons inspect all bits of `x` in C++, so require all 32 low bits valid AND all upper bits >= 32 proven 0!
                if (x->validMask != 0xFFFFFFFFU || !x->upperBitsZero) return std::nullopt;

                BoolSop eqRes;
                if (*cOpt > 0xFFFFFFFFULL) {
                    eqRes = isNe ? BoolSop::makeTrue() : BoolSop::makeFalse();
                } else if (*cOpt == 0ULL) {
                    BoolSop any = BoolSop::makeFalse();
                    for (unsigned b = 0; b < 32U; ++b) {
                        auto nxt = BoolSop::makeOr(any, x->bits[b]);
                        if (!nxt) return std::nullopt;
                        any = std::move(*nxt);
                    }
                    if (isNe) {
                        SymVec32 out;
                        out.bits[0] = std::move(any);
                        out.validMask = 0xFFFFFFFFU;
                        out.upperBitsZero = true;
                        return out;
                    }
                    auto neg = BoolSop::makeNot(any);
                    if (!neg) return std::nullopt;
                    eqRes = std::move(*neg);
                } else {
                    const std::uint32_t c32 = static_cast<std::uint32_t>(*cOpt);
                    BoolSop conj = BoolSop::makeTrue();
                    for (unsigned b = 0; b < 32U; ++b) {
                        if ((c32 >> b) & 1U) {
                            auto nxt = BoolSop::makeAnd(conj, x->bits[b]);
                            if (!nxt) return std::nullopt;
                            conj = std::move(*nxt);
                        } else if (!x->bits[b].isFalse()) {
                            auto neg = BoolSop::makeNot(x->bits[b]);
                            if (!neg) return std::nullopt;
                            auto nxt = BoolSop::makeAnd(conj, *neg);
                            if (!nxt) return std::nullopt;
                            conj = std::move(*nxt);
                        }
                        if (conj.isFalse()) break;
                    }
                    eqRes = std::move(conj);
                    if (isNe) {
                        auto neg = BoolSop::makeNot(eqRes);
                        if (!neg) return std::nullopt;
                        eqRes = std::move(*neg);
                    }
                }
                SymVec32 out;
                out.bits[0] = std::move(eqRes);
                out.validMask = 0xFFFFFFFFU;
                out.upperBitsZero = true;
                return out;
            }
        }

        // Shifts `<<` and `>>`
        if (const auto pos = findTopLevelSep(sv, " << ", /*fromRight=*/true); pos != std::string_view::npos) {
            const auto shOpt = parseUintLit(stripOuterParens(sv.substr(pos + 4)));
            if (!shOpt || *shOpt >= 64ULL) return std::nullopt;
            auto l = eval(sv.substr(0, pos), depth + 1);
            if (!l) return std::nullopt;
            const unsigned s = static_cast<unsigned>(*shOpt);
            if (s == 0U) return l;
            SymVec32 out;
            out.upperBitsZero = false;
            out.validMask = (s >= 32U) ? 0xFFFFFFFFU : ((l->validMask << s) | ((1U << s) - 1U));
            for (unsigned b = s; b < 32U; ++b) out.bits[b] = std::move(l->bits[b - s]);
            return out;
        }
        if (const auto pos = findTopLevelSep(sv, " >> ", /*fromRight=*/true); pos != std::string_view::npos) {
            const auto shOpt = parseUintLit(stripOuterParens(sv.substr(pos + 4)));
            if (!shOpt || *shOpt >= 64ULL) return std::nullopt;
            const auto lhsRaw = stripOuterParens(sv.substr(0, pos));
            auto l = eval(lhsRaw, depth + 1);
            if (!l) return std::nullopt;
            const unsigned s = static_cast<unsigned>(*shOpt);
            if (s == 0U) return l;
            if (s >= 32U) {
                if (!l->upperBitsZero) return std::nullopt;
                return SymVec32::makeConst(0U, /*hiZero=*/true);
            }
            SymVec32 out;
            out.upperBitsZero = l->upperBitsZero;
            const std::uint32_t lowValidMask = (l->validMask >> s);
            const std::uint32_t hiFillMask = l->upperBitsZero ? (~0U << (32U - s)) : 0U;
            out.validMask = lowValidMask | hiFillMask;
            for (unsigned b = 0; b + s < 32U; ++b) out.bits[b] = std::move(l->bits[b + s]);
            return out;
        }

        // Unary `~` and `!`
        if (sv.front() == '~') {
            auto inner = eval(sv.substr(1), depth + 1);
            if (!inner) return std::nullopt;
            for (unsigned b = 0; b < 32U; ++b) {
                if ((inner->validMask >> b) & 1U) {
                    auto neg = BoolSop::makeNot(inner->bits[b]);
                    if (!neg) return std::nullopt;
                    inner->bits[b] = std::move(*neg);
                }
            }
            inner->upperBitsZero = false;
            return inner;
        }
        if (sv.front() == '!') {
            auto inner = eval(sv.substr(1), depth + 1);
            if (!inner || inner->validMask != 0xFFFFFFFFU || !inner->upperBitsZero) return std::nullopt;
            BoolSop any = BoolSop::makeFalse();
            for (unsigned b = 0; b < 32U; ++b) {
                auto nxt = BoolSop::makeOr(any, inner->bits[b]);
                if (!nxt) return std::nullopt;
                any = std::move(*nxt);
            }
            auto neg = BoolSop::makeNot(any);
            if (!neg) return std::nullopt;
            SymVec32 out;
            out.bits[0] = std::move(*neg);
            out.validMask = 0xFFFFFFFFU;
            out.upperBitsZero = true;
            return out;
        }

        // Integer literal
        if (auto lit = parseUintLit(sv)) {
            return SymVec32::makeConst(static_cast<std::uint32_t>(*lit & 0xFFFFFFFFULL), (*lit >> 32) == 0ULL);
        }

        // Known symbolic variable or previously published array element `arr[idx]`
        const std::string key(sv);
        if (const auto it = env.find(key); it != env.end()) {
            return it->second;
        }

        // Bind primary input word `srcVar` on first unknown pure identifier!
        if (srcVar.empty() && isValidIdentSv(sv) &&
            !sv.starts_with("grh_active_") && !sv.starts_with("grh_chg_") &&
            !sv.starts_with("grh_value_") && !sv.starts_with("grh_seg_chg_")) {
            srcVar = key;
            auto w = SymVec32::makeInputWord(srcKnown32Bit);
            env[key] = w;
            return w;
        }
        return std::nullopt;
    }
};

struct PlaPubStmt {
    std::size_t stmtIdx = 0;
    std::string nextRhs;
    std::string dstPrefix;
    std::size_t dstIndex = 0;
    bool isU8 = true;
    bool usesXorChangeBit = false;
    std::vector<UnpackEffect> effects;
};

inline std::optional<PlaPubStmt> parseGeneralPubStmt(const emit::ModelStatement& st, std::size_t stmtIdx) {
    if (st.code.find("auto next = static_cast<std::uint") == std::string::npos) return std::nullopt;
    const auto lines = splitLinesTrimmed(st.code);
    if (lines.size() < 4 || lines.front() != "{" || lines.back() != "}") return std::nullopt;

    const auto l0 = lines[1];
    bool isU8 = false;
    std::string_view rhs0;
    constexpr std::string_view kU8Pfx  = "auto next = static_cast<std::uint8_t>(";
    constexpr std::string_view kU32Pfx = "auto next = static_cast<std::uint32_t>(";
    if (l0.starts_with(kU8Pfx) && l0.ends_with(");")) {
        isU8 = true;
        rhs0 = stripOuterParens(l0.substr(kU8Pfx.size(), l0.size() - kU8Pfx.size() - 2));
    } else if (l0.starts_with(kU32Pfx) && l0.ends_with(");")) {
        isU8 = false;
        rhs0 = stripOuterParens(l0.substr(kU32Pfx.size(), l0.size() - kU32Pfx.size() - 2));
    } else {
        return std::nullopt;
    }

    // Form A: 3 inner lines (`next`, `chgVar |= static_cast<std::uint8_t>(next != dst);`, `dst = next;`)
    if (lines.size() == 5 && lines[3].ends_with(" = next;")) {
        const auto dstSv = trimSv(lines[3].substr(0, lines[3].size() - 8));
        auto dstRef = parseP13ArrayRef(dstSv, /*allowFrame=*/false, /*allow2D=*/false);
        if (!dstRef) return std::nullopt;
        const std::string expectTail = " |= static_cast<std::uint8_t>(next != " + std::string(dstSv) + ");";
        if (!lines[2].ends_with(expectTail)) return std::nullopt;
        const auto chgVar = trimSv(lines[2].substr(0, lines[2].size() - expectTail.size()));
        if (!isValidIdentSv(chgVar)) return std::nullopt;
        PlaPubStmt pub{stmtIdx, std::string(rhs0), std::move(dstRef->prefix), dstRef->index, isU8, false, {}};
        pub.effects.push_back(UnpackEffect{UnpackEffect::Kind::ChgVar, std::string(chgVar), {}, {}, 1ULL, 0, false, false});
        return pub;
    }

    // Form B: standard multi-mask publish block
    if (lines.size() < 6) return std::nullopt;
    bool usesXor = false;
    std::string dstSv;
    {
        const auto l1 = lines[2];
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

    std::size_t idx = 3;
    if (idx + 1 < lines.size() && lines[idx] == "const auto change_mask = -static_cast<std::uint64_t>(change_bit);") {
        ++idx;
    }
    if (idx + 1 >= lines.size() || lines[idx] != (dstSv + " = next;")) return std::nullopt;
    ++idx;

    PlaPubStmt pub{stmtIdx, std::string(rhs0), std::move(dstRef->prefix), dstRef->index, isU8, usesXor, {}};
    for (; idx + 1 < lines.size(); ++idx) {
        auto ln = lines[idx];
        if (!ln.ends_with(";")) return std::nullopt;
        ln.remove_suffix(1);

        if (const auto pos = ln.find(" |= scalarActivityMask(change_mask & "); pos != std::string_view::npos) {
            if (!ln.ends_with(")")) return std::nullopt;
            const auto var = trimSv(ln.substr(0, pos));
            const auto mOpt = parseUintLit(ln.substr(pos + 37, ln.size() - pos - 38));
            if (!isValidIdentSv(var) || !mOpt) return std::nullopt;
            pub.effects.push_back(UnpackEffect{UnpackEffect::Kind::ActiveMask64, std::string(var), {}, {}, *mOpt, 0, true, false});
            continue;
        }
        if (const auto pos = ln.find(" |= change_mask != 0"); pos != std::string_view::npos && pos + 20 == ln.size()) {
            const auto var = trimSv(ln.substr(0, pos));
            if (!isValidIdentSv(var)) return std::nullopt;
            pub.effects.push_back(UnpackEffect{UnpackEffect::Kind::ValueChanged, std::string(var), {}, {}, 1ULL, 0, false, false});
            continue;
        }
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
            pub.effects.push_back(UnpackEffect{
                UnpackEffect::Kind::SyncOrByte,
                std::string(syncPfx) + "::orByte(" + std::string(syncTgt) + ")",
                std::string(syncPfx), std::string(syncTgt),
                m8, sh, isNeg, isRaw});
            continue;
        }
        if (const auto pos = ln.find(" |= "); pos != std::string_view::npos) {
            const auto var = trimSv(ln.substr(0, pos));
            const auto rhs = trimSv(ln.substr(pos + 4));
            if (!isValidIdentSv(var)) return std::nullopt;
            std::uint8_t m8 = 0, sh = 0;
            bool isNeg = false, isRaw = false;
            if (!parseChangeBitByteExpr(rhs, m8, sh, isNeg, isRaw)) return std::nullopt;
            pub.effects.push_back(UnpackEffect{
                UnpackEffect::Kind::ActiveMask8, std::string(var), {}, {}, m8, sh, isNeg, isRaw});
            continue;
        }
        return std::nullopt;
    }
    return pub;
}

inline bool isBytePoolPrefix(std::string_view prefix,
                             const std::unordered_set<std::string>& bytePools) {
    if (bytePools.empty()) return false;
    const auto row = prefix.find('[');
    if (row == std::string_view::npos)
        return bytePools.contains(std::string(prefix)) || prefix.starts_with("grh_ps_snap_");
    return prefix.ends_with(']') && prefix.find('[', row + 1) == std::string_view::npos &&
           bytePools.contains(std::string(prefix.substr(0, row)) + "[]");
}

inline bool runPlaMultiSliceDecodePass(std::vector<emit::ModelStatement>& stmts,
                                       ArrayLoopOptStats& stats,
                                       std::size_t& uid,
                                       bool allowDeclSweep = true,
                                       const std::unordered_set<std::string>* liveOutsideVars = nullptr,
                                       const std::unordered_set<std::string>& bytePools = {}) {
    if (!core::generationFlag("progsynth-p15-pla", true)) return false;
    if (stmts.size() < 12) return false;

    const auto depths = computeBraceDepths(stmts);

    // Track variables known to hold <= 32-bit values (`uint8_t` / `uint16_t` / `uint32_t` local decls, or `const auto w = arr32[idx];`),
    // AND bitwise-NOT 32-bit word aliases (`arr32[idx] = (~baseW) & 0xffffffffULL; const auto invW = arr32[idx];`)!
    std::unordered_set<std::string> knownU32Cells;
    std::unordered_set<std::string> knownU32Vars;
    std::unordered_map<std::string, std::string> invCellToBaseVar;
    std::unordered_map<std::string, std::string> invVarToBaseVar;
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        if (depths[i] != 0) continue;
        if (auto pub = parseGeneralPubStmt(stmts[i], i); pub && !pub->isU8) {
            const std::string cellKey = pub->dstPrefix + "[" + std::to_string(pub->dstIndex) + "]";
            knownU32Cells.insert(cellKey);
            // Check `((~(baseVar)) & 0xffffffffULL)`
            auto r = stripOuterParens(pub->nextRhs);
            if (r.ends_with("& 0xffffffffULL")) {
                auto lp = stripOuterParens(r.substr(0, r.size() - 15));
                if (!lp.empty() && lp.front() == '~') {
                    auto bVar = stripOuterParens(lp.substr(1));
                    if (isValidIdentSv(bVar)) {
                        invCellToBaseVar[cellKey] = std::string(bVar);
                    }
                }
            }
            continue;
        }
        const auto lines = splitLinesTrimmed(stmts[i].code);
        for (const auto ln : lines) {
            for (std::string_view pfx : {std::string_view("std::uint32_t "),
                                         std::string_view("std::uint16_t "),
                                         std::string_view("std::uint8_t ")}) {
                if (ln.starts_with(pfx) && ln.ends_with("{};")) {
                    const auto v = trimSv(ln.substr(pfx.size(), ln.size() - pfx.size() - 3));
                    if (isValidIdentSv(v)) knownU32Vars.insert(std::string(v));
                }
            }
            if (ln.starts_with("const auto ") && ln.ends_with(";")) {
                const auto eq = ln.find(" = ");
                if (eq != std::string_view::npos) {
                    const auto v = trimSv(ln.substr(11, eq - 11));
                    const auto rhs = std::string(trimSv(ln.substr(eq + 3, ln.size() - eq - 4)));
                    if (isValidIdentSv(v) && knownU32Cells.contains(rhs)) {
                        knownU32Vars.insert(std::string(v));
                        if (const auto itInv = invCellToBaseVar.find(rhs); itInv != invCellToBaseVar.end()) {
                            invVarToBaseVar[std::string(v)] = itInv->second;
                        }
                    }
                }
            }
        }
    }

    struct HelperStmt {
        std::size_t stmtIdx = 0;
        std::string lhsVar;
        bool isConstAutoDecl = false;
        std::string origCode;
        bool dependsOnDst = false;
    };

    struct LaneRecord {
        PlaPubStmt pub;
        LoweredPlaByte pla;
    };

    bool anyChanged = false;
    std::unordered_set<std::string> deadVarsAll;

    std::size_t i = 0;
    while (i < stmts.size()) {
        if (depths[i] != 0 || stmts[i].code.empty()) { ++i; continue; }
        auto firstPub = parseGeneralPubStmt(stmts[i], i);
        if (!firstPub || !firstPub->isU8 || !isBytePoolPrefix(firstPub->dstPrefix, bytePools)) { ++i; continue; }

        PlaDecodeContext ctx;
        // Pre-seed if `firstPub->nextRhs` starts from a known `~baseVar` alias, or a known <=32-bit local var!
        for (const auto& [invV, baseV] : invVarToBaseVar) {
            if (firstPub->nextRhs.find(invV) != std::string::npos) {
                ctx.srcVar = baseV;
                ctx.srcKnown32Bit = knownU32Vars.contains(baseV);
                ctx.env[baseV] = SymVec32::makeInputWord(ctx.srcKnown32Bit);
                SymVec32 nw;
                nw.validMask = 0xFFFFFFFFU;
                nw.upperBitsZero = true;
                for (unsigned b = 0; b < 32U; ++b) nw.bits[b] = BoolSop::makeBit(b, false);
                ctx.env[invV] = nw;
                break;
            }
        }
        if (ctx.srcVar.empty()) {
            for (const auto& u32v : knownU32Vars) {
                if (firstPub->nextRhs.find(u32v) != std::string::npos) {
                    // Verify whole-identifier match before pre-binding `ctx.srcKnown32Bit`
                    std::size_t p = 0;
                    while ((p = firstPub->nextRhs.find(u32v, p)) != std::string::npos) {
                        const bool lOk = (p == 0) || !isIdentChar(firstPub->nextRhs[p - 1]);
                        const std::size_t aft = p + u32v.size();
                        const bool rOk = (aft == firstPub->nextRhs.size()) || !isIdentChar(firstPub->nextRhs[aft]);
                        if (lOk && rOk) {
                            ctx.srcVar = u32v;
                            ctx.srcKnown32Bit = true;
                            ctx.env[u32v] = SymVec32::makeInputWord(true);
                            break;
                        }
                        p = aft;
                    }
                    if (!ctx.srcVar.empty()) break;
                }
            }
        }
        auto firstSym = ctx.eval(firstPub->nextRhs);
        if (!firstSym || ctx.srcVar.empty() || (firstSym->validMask & 0xFFU) != 0xFFU) { ++i; continue; }
        // Also populate any `invVar` whose base matches `ctx.srcVar`!
        for (const auto& [invV, baseV] : invVarToBaseVar) {
            if (baseV == ctx.srcVar && !ctx.env.contains(invV)) {
                SymVec32 nw;
                nw.validMask = 0xFFFFFFFFU;
                nw.upperBitsZero = true;
                for (unsigned b = 0; b < 32U; ++b) nw.bits[b] = BoolSop::makeBit(b, false);
                ctx.env[invV] = nw;
            }
        }
        firstSym->truncateToWidth(8U);
        auto firstPla = lowerSymVecToPlaByte(*firstSym);
        if (!firstPla) { ++i; continue; }

        const std::string dstPrefix = firstPub->dstPrefix;
        const std::size_t baseIdx = firstPub->dstIndex;
        ctx.env[dstPrefix + "[" + std::to_string(baseIdx) + "]"] = *firstSym;

        std::vector<LaneRecord> lanes;
        lanes.push_back(LaneRecord{std::move(*firstPub), std::move(*firstPla)});
        std::vector<HelperStmt> helpers;
        std::vector<std::size_t> hoistedSidePubs; // e.g. `grh_storage_331[2537] = (~w) & 0xffffffff`

        std::size_t lastMatchedStmt = i;
        std::vector<HelperStmt> pendingHelpers;
        std::vector<std::size_t> pendingSidePubs;

        std::size_t j = i + 1;
        while (j < stmts.size()) {
            if (stmts[j].code.empty()) { ++j; continue; }
            if (depths[j] != 0) break;

            // Case 1: Publish block
            if (auto pub = parseGeneralPubStmt(stmts[j], j)) {
                if (pub->isU8 && pub->dstPrefix == dstPrefix && pub->dstIndex == baseIdx + lanes.size()) {
                    auto sym = ctx.eval(pub->nextRhs);
                    if (!sym || (sym->validMask & 0xFFU) != 0xFFU) break;
                    sym->truncateToWidth(8U);
                    auto pla = lowerSymVecToPlaByte(*sym);
                    if (!pla) break;
                    ctx.env[dstPrefix + "[" + std::to_string(pub->dstIndex) + "]"] = *sym;
                    lanes.push_back(LaneRecord{std::move(*pub), std::move(*pla)});
                    for (auto& h : pendingHelpers) helpers.push_back(std::move(h));
                    pendingHelpers.clear();
                    for (std::size_t sp : pendingSidePubs) hoistedSidePubs.push_back(sp);
                    pendingSidePubs.clear();
                    lastMatchedStmt = j;
                    ++j;
                    continue;
                }
                // Disjoint auxiliary word publish (such as `grh_storage_331[2537] = (~w) & 0xffffffffULL`)
                // whose target array != `dstPrefix`, has zero references to `dstPrefix` or pending helpers,
                // and whose effects are purely commutative `|=` masks!
                if (!pub->isU8 && pub->dstPrefix != dstPrefix &&
                    stmts[j].code.find(dstPrefix) == std::string::npos &&
                    pendingHelpers.empty()) {
                    auto sym = ctx.eval(pub->nextRhs);
                    if (sym && sym->validMask == 0xFFFFFFFFU) {
                        sym->upperBitsZero = true; // `static_cast<std::uint32_t>` in `!pub->isU8`
                        ctx.env[pub->dstPrefix + "[" + std::to_string(pub->dstIndex) + "]"] = *sym;
                        pendingSidePubs.push_back(j);
                        ++j;
                        continue;
                    }
                }
                break;
            }

            // Case 2: Single-line pure SSA helper (`const auto v = ...;` or `grh_l_* = static_cast<std::uint8_t>(...);`)
            const auto lines = splitLinesTrimmed(stmts[j].code);
            if (lines.size() != 1) break;
            const auto ln = lines[0];
            if (ln.starts_with("const auto ") && ln.ends_with(";")) {
                const auto eq = ln.find(" = ");
                if (eq == std::string_view::npos) break;
                const auto v = trimSv(ln.substr(11, eq - 11));
                const auto rhs = trimSv(ln.substr(eq + 3, ln.size() - eq - 4));
                if (!isValidIdentSv(v) || v == ctx.srcVar) break;
                auto sym = ctx.eval(rhs);
                if (!sym) break;
                ctx.env[std::string(v)] = *sym;
                const bool depDst = (rhs.find(dstPrefix + "[") != std::string_view::npos);
                pendingHelpers.push_back(HelperStmt{j, std::string(v), true, stmts[j].code, depDst});
                ++j;
                continue;
            }
            std::string_view lhs, rhs;
            if (parseSimpleAssign(ln, lhs, rhs) && isValidIdentSv(lhs) && lhs != ctx.srcVar &&
                lhs.starts_with("grh_l_")) {
                if (!rhs.starts_with("static_cast<std::uint8_t>(")) break;
                auto sym = ctx.eval(rhs);
                if (!sym || (sym->validMask & 0xFFU) != 0xFFU) break;
                sym->truncateToWidth(8U);
                ctx.env[std::string(lhs)] = *sym;
                const bool depDst = (rhs.find(dstPrefix + "[") != std::string_view::npos);
                pendingHelpers.push_back(HelperStmt{j, std::string(lhs), false, stmts[j].code, depDst});
                ++j;
                continue;
            }
            break;
        }

        // Require either `>= 16` lanes OR (`>= 12` lanes with at least one non-1bit-unpack PLA/multi-slice lane)
        bool hasGeneralPla = false;
        for (const auto& lr : lanes) {
            if (!lr.pla.isSlice || lr.pla.mask != 1U || lr.pla.xorByte != 0U) {
                hasGeneralPla = true;
                break;
            }
        }
        if (lanes.size() < 12U || (!hasGeneralPla && lanes.size() < 16U)) {
            i = lastMatchedStmt + 1;
            continue;
        }

        // Determine which helper variables defined in `[i .. lastMatchedStmt]` have live uses OUTSIDE `[i .. lastMatchedStmt]`!
        // Build identifier counts strictly outside `[i .. lastMatchedStmt]`.
        std::unordered_map<std::string, std::size_t> outsideCounts;
        std::unordered_set<std::string> topU8Decls;
        for (std::size_t s = 0; s < stmts.size(); ++s) {
            if (s >= i && s <= lastMatchedStmt) continue;
            const std::string_view code = stmts[s].code;
            for (const auto dl : splitLinesTrimmed(code)) {
                if (dl.starts_with("std::uint8_t ") && dl.ends_with("{};")) {
                    const auto v = trimSv(dl.substr(13, dl.size() - 16));
                    if (isValidIdentSv(v)) topU8Decls.insert(std::string(v));
                }
            }
            std::size_t p = 0;
            while (p < code.size()) {
                const char c = code[p];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                    const std::size_t stPos = p++;
                    while (p < code.size() && isIdentChar(code[p])) ++p;
                    const auto tok = code.substr(stPos, p - stPos);
                    if (tok.starts_with("grh_")) ++outsideCounts[std::string(tok)];
                } else {
                    ++p;
                }
            }
        }

        // Also ensure NO helper variable that needs to be re-emitted post-run depends on another dead helper
        // (propagate liveness backwards through `helpers`!).
        std::unordered_set<std::string> liveHelperSet;
        for (const auto& h : helpers) {
            const std::size_t declCnt = (!h.isConstAutoDecl && topU8Decls.contains(h.lhsVar)) ? 1U : 0U;
            if (outsideCounts[h.lhsVar] > declCnt ||
                (liveOutsideVars != nullptr && liveOutsideVars->contains(h.lhsVar))) {
                liveHelperSet.insert(h.lhsVar);
            }
        }
        for (std::size_t hi = helpers.size(); hi > 0; --hi) {
            const auto& h = helpers[hi - 1];
            if (!liveHelperSet.contains(h.lhsVar)) continue;
            const std::string_view code = h.origCode;
            std::size_t p = 0;
            while (p < code.size()) {
                const char c = code[p];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                    const std::size_t stPos = p++;
                    while (p < code.size() && isIdentChar(code[p])) ++p;
                    const auto tok = code.substr(stPos, p - stPos);
                    if (tok != h.lhsVar && tok.starts_with("grh_")) {
                        liveHelperSet.insert(std::string(tok));
                    }
                } else {
                    ++p;
                }
            }
        }

        // Safety check: `srcVar` must not be modified inside `[i .. lastMatchedStmt]`!
        bool srcClobbered = false;
        for (const auto& h : helpers) {
            if (h.lhsVar == ctx.srcVar) { srcClobbered = true; break; }
        }
        if (srcClobbered) {
            i = lastMatchedStmt + 1;
            continue;
        }

        // Build synthesized C++!
        std::string out;
        out.reserve(4096 + lanes.size() * 96);

        // 1. Emit any hoisted disjoint auxiliary word publishes (e.g. `grh_storage_331[2537]`) FIRST!
        for (std::size_t sp : hoistedSidePubs) {
            out += stmts[sp].code;
            out.push_back('\n');
        }

        // 2. Emit chunked 32-byte AVX2 / 16-byte SSE2 PLA & Multi-Slice evaluation + diff-gated publish!
        out += "{\n";
        out += "const std::uint32_t grh_ps_pla_w = static_cast<std::uint32_t>(" + ctx.srcVar + ");\n";
        out += "auto* const grh_ps_pla_dst = &" + dstPrefix + "[" + std::to_string(baseIdx) + "];\n";

        std::size_t off = 0;
        while (off < lanes.size()) {
            const std::size_t rem = lanes.size() - off;
            const std::size_t chunkW = (rem >= 32U) ? 32U : (rem > 16U ? rem : rem);
            const bool use32 = (chunkW > 16U);
            const std::size_t vecW = use32 ? 32U : 16U;
            const std::size_t numV32 = vecW / 8U; // 4 for 32B, 2 for 16B
            const std::uint32_t laneMask = (chunkW == 32U) ? 0xFFFFFFFFU : ((1U << chunkW) - 1U);
            const std::size_t cid = uid++;

            bool needNonCanonGuard = false;
            for (std::size_t k = 0; k < chunkW; ++k) {
                const auto& pub = lanes[off + k].pub;
                if (!pub.usesXorChangeBit) continue;
                for (const auto& ef : pub.effects) {
                    if (ef.kind != UnpackEffect::Kind::ValueChanged && ef.kind != UnpackEffect::Kind::ChgVar) {
                        needNonCanonGuard = true;
                        break;
                    }
                }
                if (needNonCanonGuard) break;
            }

            out += "{\n";
            out += "using V8 = std::uint8_t __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            out += "using S8 = char __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            out += "using V32 = std::uint32_t __attribute__((vector_size(32)));\n";
            out += "using U8x8 = std::uint8_t __attribute__((vector_size(8)));\n";
            out += "const V8 vz{};\n";
            out += "#if defined(__AVX2__)\n";
            out += "const V32 vw = {grh_ps_pla_w,grh_ps_pla_w,grh_ps_pla_w,grh_ps_pla_w,"
                   "grh_ps_pla_w,grh_ps_pla_w,grh_ps_pla_w,grh_ps_pla_w};\n";
            out += "std::uint64_t vn_u64[" + std::to_string(numV32) + "];\n";

            for (std::size_t g = 0; g < numV32; ++g) {
                const std::size_t baseL = g * 8U;
                bool anySlice = false;
                std::size_t maxCubes = 0;
                std::uint32_t shA[8]{}, mkA[8]{}, xrA[8]{};
                for (std::size_t q = 0; q < 8U; ++q) {
                    const std::size_t lk = baseL + q;
                    if (lk >= chunkW) continue;
                    const auto& pl = lanes[off + lk].pla;
                    if (pl.isSlice) {
                        shA[q] = pl.shift;
                        mkA[q] = pl.mask;
                        xrA[q] = pl.xorByte;
                        if (pl.mask != 0U || pl.xorByte != 0U) anySlice = true;
                    } else {
                        maxCubes = std::max(maxCubes, pl.cubes.size());
                    }
                }

                auto fmtV32 = [](const std::uint32_t a[8]) {
                    std::string s = "{";
                    for (int q = 0; q < 8; ++q) {
                        if (q) s += ",";
                        s += std::to_string(a[q]) + "U";
                    }
                    s += "}";
                    return s;
                };

                out += "{\n";
                if (anySlice) {
                    out += "const V32 vsh = " + fmtV32(shA) + ";\n";
                    out += "const V32 vmk = " + fmtV32(mkA) + ";\n";
                    out += "const V32 vxr = " + fmtV32(xrA) + ";\n";
                    out += "V32 vr = ((vw >> vsh) & vmk) ^ vxr;\n";
                } else {
                    out += "V32 vr{};\n";
                }
                for (std::size_t c = 0; c < maxCubes; ++c) {
                    std::uint32_t andA[8]{}, patA[8]{}, wgtA[8]{};
                    for (std::size_t q = 0; q < 8U; ++q) {
                        const std::size_t lk = baseL + q;
                        if (lk < chunkW && !lanes[off + lk].pla.isSlice && c < lanes[off + lk].pla.cubes.size()) {
                            andA[q] = lanes[off + lk].pla.cubes[c].mask;
                            patA[q] = lanes[off + lk].pla.cubes[c].pat;
                            wgtA[q] = lanes[off + lk].pla.cubes[c].weight;
                        } else {
                            andA[q] = 0U;
                            patA[q] = 1U; // `(w & 0) == 1` is identically False!
                            wgtA[q] = 0U;
                        }
                    }
                    out += "vr |= (__builtin_bit_cast(V32, (vw & V32" + fmtV32(andA) + ") == V32" +
                           fmtV32(patA) + ") & V32" + fmtV32(wgtA) + ");\n";
                }
                out += "const U8x8 b8 = __builtin_convertvector(vr, U8x8);\n";
                out += "__builtin_memcpy(&vn_u64[" + std::to_string(g) + "], &b8, 8U);\n";
                out += "}\n";
            }
            out += "V8 vn; __builtin_memcpy(&vn, vn_u64, " + std::to_string(vecW) + "U);\n";
            out += "#else\n";
            out += "std::uint8_t vn_a[" + std::to_string(vecW) + "]{};\n";
            for (std::size_t k = 0; k < chunkW; ++k) {
                const auto& pl = lanes[off + k].pla;
                if (pl.isSlice) {
                    out += "vn_a[" + std::to_string(k) + "] = static_cast<std::uint8_t>((((grh_ps_pla_w >> " +
                           std::to_string(pl.shift) + "U) & " + std::to_string(pl.mask) + "U) ^ " +
                           std::to_string(pl.xorByte) + "U));\n";
                } else if (pl.cubes.empty()) {
                    out += "vn_a[" + std::to_string(k) + "] = 0U;\n";
                } else {
                    out += "vn_a[" + std::to_string(k) + "] = static_cast<std::uint8_t>(";
                    for (std::size_t c = 0; c < pl.cubes.size(); ++c) {
                        if (c) out += " | ";
                        out += "(((grh_ps_pla_w & " + std::to_string(pl.cubes[c].mask) + "U) == " +
                               std::to_string(pl.cubes[c].pat) + "U) ? " +
                               std::to_string(pl.cubes[c].weight) + "U : 0U)";
                    }
                    out += ");\n";
                }
            }
            out += "V8 vn; __builtin_memcpy(&vn, vn_a, " + std::to_string(vecW) + "U);\n";
            out += "#endif\n";

            // Load `vo`, compute `dm`, and ONLY store `vn` + update coalesced masks when `dm != 0U`!
            out += "V8 vo{};\n";
            out += "__builtin_memcpy(&vo, grh_ps_pla_dst + " + std::to_string(off) + "U, " + std::to_string(chunkW) + "U);\n";
            const std::string dmVar = "dm_" + std::to_string(cid);
            if (use32) {
                out += "#if defined(__AVX2__)\n";
                out += "const std::uint32_t " + dmVar +
                       " = (~static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256(__builtin_bit_cast(S8, static_cast<V8>(vo == vn))))) & " +
                       std::to_string(laneMask) + "U;\n";
                out += "#else\n";
            } else {
                out += "#if defined(__SSE2__)\n";
                out += "const std::uint32_t " + dmVar +
                       " = (~static_cast<std::uint32_t>(__builtin_ia32_pmovmskb128(__builtin_bit_cast(S8, static_cast<V8>(vo == vn))))) & " +
                       std::to_string(laneMask) + "U;\n";
                out += "#else\n";
            }
            out += "std::uint32_t " + dmVar + " = 0U;\n";
            out += "for (std::size_t q = 0; q < " + std::to_string(chunkW) + "U; ++q) " +
                   dmVar + " |= (static_cast<std::uint32_t>(vo[q] != vn[q]) << q);\n";
            out += "#endif\n";

            std::map<std::pair<std::string, std::uint64_t>, std::uint32_t> grpAm64;
            std::map<std::pair<std::string, std::uint8_t>, std::uint32_t> grpAm8;
            std::map<std::string, std::uint32_t> grpVc;
            std::map<std::string, std::uint32_t> grpChg;
            std::map<std::tuple<std::string, std::string, std::uint8_t>, std::uint32_t> grpSync;

            // Note: for multi-bit slice lanes (`mask > 1` or `xorByte > 1`) that use `usesXorChangeBit`
            // on byte/shifted effects (`ActiveMask8` / `SyncOrByte` with `cb << sh`), `cb = vn ^ vo` can be `>= 2`
            // even on canonical multi-bit values! Check whether ANY lane in this chunk has multi-bit `usesXorChangeBit`
            // feeding `ActiveMask8`/`SyncOrByte` without `isNegMask`!
            bool hasMultiBitRawXorByteEffect = false;
            for (std::size_t k = 0; k < chunkW; ++k) {
                const std::uint32_t bit = (1U << k);
                const auto& lr = lanes[off + k];
                bool canExceedOne = lr.pla.isSlice && ((lr.pla.mask | lr.pla.xorByte) > 1U);
                if (!lr.pla.isSlice) {
                    for (const auto& c : lr.pla.cubes) {
                        if (c.weight > 1U) { canExceedOne = true; break; }
                    }
                }
                for (const auto& ef : lr.pub.effects) {
                    if (canExceedOne && lr.pub.usesXorChangeBit &&
                        ef.kind != UnpackEffect::Kind::ValueChanged && ef.kind != UnpackEffect::Kind::ChgVar) {
                        hasMultiBitRawXorByteEffect = true;
                    }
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

            out += "if (" + dmVar + " != 0U) {\n";
            out += "__builtin_memcpy(grh_ps_pla_dst + " + std::to_string(off) + "U, &vn, " + std::to_string(chunkW) + "U);\n";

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

            auto emitExactPerLaneEffects = [&](std::string& dst) {
                for (std::size_t k = 0; k < chunkW; ++k) {
                    const auto& pub = lanes[off + k].pub;
                    dst += "{ const std::uint8_t cb = " +
                           (pub.usesXorChangeBit
                                ? ("static_cast<std::uint8_t>(vn[" + std::to_string(k) + "] ^ vo[" + std::to_string(k) + "])")
                                : ("static_cast<std::uint8_t>(vn[" + std::to_string(k) + "] != vo[" + std::to_string(k) + "])")) +
                           "; [[maybe_unused]] const auto cm = -static_cast<std::uint64_t>(cb);\n";
                    for (const auto& ef : pub.effects) {
                        switch (ef.kind) {
                        case UnpackEffect::Kind::ActiveMask64:
                            dst += ef.target + " |= scalarActivityMask(cm & " + std::to_string(ef.mask) + "ULL);\n";
                            break;
                        case UnpackEffect::Kind::ActiveMask8:
                            if (ef.isNegMask) dst += ef.target + " |= static_cast<std::uint8_t>(-cb) & " + std::to_string(ef.mask) + "U;\n";
                            else if (ef.shift == 0) dst += ef.target + " |= cb;\n";
                            else dst += ef.target + " |= static_cast<std::uint8_t>(cb << " + std::to_string(ef.shift) + "U);\n";
                            break;
                        case UnpackEffect::Kind::ValueChanged:
                            dst += ef.target + " |= (cm != 0ULL);\n";
                            break;
                        case UnpackEffect::Kind::ChgVar:
                            dst += ef.target + " |= static_cast<std::uint8_t>(vn[" + std::to_string(k) + "] != vo[" + std::to_string(k) + "]);\n";
                            break;
                        case UnpackEffect::Kind::SyncOrByte:
                            if (ef.isNegMask) dst += ef.syncPrefix + "::orByte(" + ef.syncTarget + ", static_cast<std::uint8_t>(-cb) & " + std::to_string(ef.mask) + "U);\n";
                            else if (ef.shift == 0) dst += ef.syncPrefix + "::orByte(" + ef.syncTarget + ", cb);\n";
                            else dst += ef.syncPrefix + "::orByte(" + ef.syncTarget + ", static_cast<std::uint8_t>(cb << " + std::to_string(ef.shift) + "U));\n";
                            break;
                        }
                    }
                    dst += "}\n";
                }
            };

            // Note on `scalarActivityMask(cm & M)`: in GRHSIM, `scalarActivityMask(x)` is `(x)` where `cm = -uint64_t(cb)`.
            // If `cb` is `{0, 1}`, `-uint64_t(cb)` is `0` or `0xFFFFFFFFFFFFFFFFULL`!
            // If `cb >= 2` (either from non-canonical `vo >= 2` on a 1-bit lane OR from a multi-bit slice lane `(W >> 15) & 0x1f`
            // where `(vn ^ vo)` is e.g. `2`, `-uint64_t(2) = 0xFFFFFFFFFFFFFFFEULL`, clearing bit 0 if `M` has bit 0 set!),
            // check `(vn ^ vo) <= 1` across all `usesXorChangeBit` lanes via `((vo ^ vn) & 0xFE) == 0`!
            if (needNonCanonGuard || hasMultiBitRawXorByteEffect) {
                out += "const V8 vhi = (vo ^ vn) & static_cast<std::uint8_t>(0xFEU);\n";
                if (use32) {
                    out += "#if defined(__AVX2__)\n";
                    out += "const std::uint32_t nc = (~static_cast<std::uint32_t>(__builtin_ia32_pmovmskb256("
                           "__builtin_bit_cast(S8, static_cast<V8>(vhi == vz))))) & " + std::to_string(laneMask) + "U;\n";
                    out += "#else\n";
                } else {
                    out += "#if defined(__SSE2__)\n";
                    out += "const std::uint32_t nc = (~static_cast<std::uint32_t>(__builtin_ia32_pmovmskb128("
                           "__builtin_bit_cast(S8, static_cast<V8>(vhi == vz))))) & " + std::to_string(laneMask) + "U;\n";
                    out += "#else\n";
                }
                out += "std::uint32_t nc = 0U; for (std::size_t q = 0; q < " + std::to_string(chunkW) +
                       "U; ++q) nc |= (static_cast<std::uint32_t>(vhi[q] != 0U) << q);\n";
                out += "#endif\n";
                out += "if (__builtin_expect(nc == 0U, 1)) {\n";
                emitGroupedFastPath(out);
                out += "} else {\n";
                emitExactPerLaneEffects(out);
                out += "}\n";
            } else {
                emitGroupedFastPath(out);
            }
            out += "}\n}\n";
            off += chunkW;
        }
        out += "}\n";

        // 3. Re-emit any helper assignments whose LHS is still live after `lastMatchedStmt`
        //    (safe because `grh_ps_pla_dst[0..N-1]` now holds the exact updated bytes!).
        for (const auto& h : helpers) {
            if (liveHelperSet.contains(h.lhsVar)) {
                out += h.origCode;
                out.push_back('\n');
            } else if (!h.isConstAutoDecl) {
                deadVarsAll.insert(h.lhsVar);
            }
        }

        auto merged = mergeStmtOrigins(stmts, i, lastMatchedStmt);
        stmts[i] = emit::ModelStatement(std::move(out), std::move(merged));
        for (std::size_t k = i + 1; k <= lastMatchedStmt; ++k) {
            stmts[k].code.clear();
            stmts[k].origin.reset();
        }
        ++stats.p15PlaDecodeRuns;
        stats.p15PlaDecodeLanes += lanes.size();
        anyChanged = true;
        i = lastMatchedStmt + 1;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
        if (allowDeclSweep) sweepDeadLocalDecls(stmts, deadVarsAll);
    }
    return anyChanged;
}

// =============================================================================
// ENGINE 2A (P15E-2a): Element-Projected `std::array<T, M>` Priority-Mux
//                      Scalarization & BMI1 `tzcnt` Winner-Index Synthesis
//   Eliminates all stack-spilling `std::array<ElemT, M>` ternary mux chains
//   (e.g. 247 9-byte `std::array<uint8_t, 9>` muxes in `compute_node_51737`,
//   `48429`, `36372`, `75957`) when root mux variables are ONLY read via
//   constant-index projections `root[col]`!
// =============================================================================

inline bool runArrayPriorityMuxProjPass(std::vector<emit::ModelStatement>& stmts,
                                        ArrayLoopOptStats& stats,
                                        std::size_t& uid,
                                        bool allowDeclSweep = true,
                                        const std::unordered_set<std::string>* liveOutsideVars = nullptr) {
    if (!core::generationFlag("progsynth-p15-pla", true)) return false;
    if (stmts.size() < 8) return false;

    bool hasStdArrayHint = false;
    for (const auto& st : stmts) {
        if (st.code.find("std::array<std::uint") != std::string::npos) {
            hasStdArrayHint = true;
            break;
        }
    }
    if (!hasStdArrayHint) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentsP13(stmts);
    P13WriteIndex writeIdx;
    writeIdx.build(stmts);

    struct ArrayTypeInfo {
        std::string elemType;
        std::size_t len = 0;
    };
    struct ArrayLeafDef {
        std::size_t stmtIdx = 0;
        std::vector<std::string> elems;
    };
    struct ArrayMuxDef {
        std::size_t stmtIdx = 0;
        std::string condExpr; // normalized without `!= 0` if possible, or full bool expr
        std::string trueVar;
        std::string falseVar;
    };

    std::unordered_map<std::string, ArrayTypeInfo> arrDecls;
    std::unordered_map<std::string, std::size_t> defCount;
    std::unordered_map<std::string, std::pair<std::string, std::size_t>> copyAliases; // dst -> (src, stmtIdx)
    std::unordered_map<std::string, ArrayLeafDef> leafDefs;
    std::unordered_map<std::string, ArrayMuxDef> muxDefs;

    // Pass 1: Discover `std::array<ElemT, M>` declarations, copy aliases, literal constructions, and ternary muxes!
    for (std::size_t i = 0; i < stmts.size(); ++i) {
        const auto lines = splitLinesTrimmed(stmts[i].code);
        for (const auto ln : lines) {
            if (ln.starts_with("std::array<std::uint") && ln.ends_with("{};")) {
                const auto gt = ln.rfind("> ");
                const auto comma = ln.find(", ");
                if (gt != std::string_view::npos && comma != std::string_view::npos && comma < gt) {
                    const auto elemTy = trimSv(ln.substr(11, comma - 11));
                    const auto lenOpt = parseUintLit(ln.substr(comma + 2, gt - comma - 2));
                    const auto var = trimSv(ln.substr(gt + 2, ln.size() - gt - 5));
                    if (lenOpt && *lenOpt >= 2ULL && *lenOpt <= 64ULL && isValidIdentSv(var)) {
                        arrDecls[std::string(var)] = ArrayTypeInfo{std::string(elemTy), static_cast<std::size_t>(*lenOpt)};
                    }
                }
            }
        }
        if (depths[i] != 0 || lines.size() != 1) continue;
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(lines[0], lhs, rhs) || !isValidIdentSv(lhs)) continue;
        const std::string lhsStr(lhs);
        if (!arrDecls.contains(lhsStr)) continue;
        ++defCount[lhsStr];

        rhs = stripOuterParens(rhs);
        // Form 1: Copy alias `arrB = arrA;`
        if (isValidIdentSv(rhs) && arrDecls.contains(std::string(rhs))) {
            copyAliases[lhsStr] = {std::string(rhs), i};
            continue;
        }
        // Form 2: Aggregate literal `arr = std::array<ElemT, M>{e_0, ..., e_{M-1}};`
        if (rhs.starts_with("std::array<") && rhs.back() == '}') {
            const auto lb = rhs.find('{');
            if (lb != std::string_view::npos) {
                const auto inner = rhs.substr(lb + 1, rhs.size() - lb - 2);
                const auto parts = splitTopLevelSepList(inner, ",");
                if (parts.size() == arrDecls[lhsStr].len) {
                    ArrayLeafDef ld;
                    ld.stmtIdx = i;
                    ld.elems.reserve(parts.size());
                    bool pureOk = true;
                    for (const auto p : parts) {
                        if (!p8_detail::isPureSimpleExpr(p)) { pureOk = false; break; }
                        ld.elems.emplace_back(p);
                    }
                    if (pureOk) leafDefs[lhsStr] = std::move(ld);
                }
            }
            continue;
        }
        // Form 3: Ternary mux `arr = ([__builtin_unpredictable](cond) ? trueArr : falseArr);`
        const auto qPos = findTopLevelSep(rhs, " ? ");
        const auto cPos = (qPos != std::string_view::npos)
            ? findTopLevelSep(rhs.substr(qPos + 3), " : ")
            : std::string_view::npos;
        if (qPos != std::string_view::npos && cPos != std::string_view::npos) {
            auto condSv = stripOuterParens(rhs.substr(0, qPos));
            if (condSv.starts_with("__builtin_unpredictable(") && condSv.back() == ')') {
                condSv = stripOuterParens(condSv.substr(24, condSv.size() - 25));
            }
            const auto tSv = stripOuterParens(rhs.substr(qPos + 3, cPos));
            const auto fSv = stripOuterParens(rhs.substr(qPos + 3 + cPos + 3));
            if (isValidIdentSv(tSv) && isValidIdentSv(fSv) &&
                arrDecls.contains(std::string(tSv)) && arrDecls.contains(std::string(fSv)) &&
                p8_detail::isPureSimpleExpr(condSv)) {
                muxDefs[lhsStr] = ArrayMuxDef{i, std::string(condSv), std::string(tSv), std::string(fSv)};
            }
        }
    }
    if (muxDefs.empty()) return false;

    auto isSsaArr = [&](const std::string& v) {
        const auto it = defCount.find(v);
        return it != defCount.end() && it->second == 1U;
    };

    // Identify mux chain internal links vs roots
    std::unordered_map<std::string, std::size_t> muxUseCount;
    for (const auto& [v, md] : muxDefs) {
        if (!isSsaArr(v)) continue;
        ++muxUseCount[md.trueVar];
        ++muxUseCount[md.falseVar];
    }

    auto isInternalChainLink = [&](const std::string& v) {
        if (!muxDefs.contains(v) || !isSsaArr(v)) return false;
        if (liveOutsideVars != nullptr && liveOutsideVars->contains(v)) return false;
        const std::size_t expected = 2U + (arrDecls.contains(v) ? 1U : 0U);
        const auto itCnt = idCounts.find(v);
        return itCnt != idCounts.end() && itCnt->second == expected && muxUseCount[v] == 1U;
    };

    // Resolve an array variable `v` to a leaf vector of M element expressions (verifying SSA & zero clobber up to `rootStmt`)!
    auto resolveLeafElems = [&](std::string v, std::size_t rootStmt) -> std::optional<std::vector<std::string>> {
        int hops = 0;
        while (copyAliases.contains(v) && isSsaArr(v) && hops < 8) {
            v = copyAliases[v].first;
            ++hops;
        }
        const auto itL = leafDefs.find(v);
        if (itL == leafDefs.end() || !isSsaArr(v) || itL->second.stmtIdx >= rootStmt) return std::nullopt;
        // Verify none of the identifiers/arrays referenced inside `elems` are written between `leafDef.stmtIdx` and `rootStmt`!
        for (const auto& el : itL->second.elems) {
            std::size_t p = 0;
            while (p < el.size()) {
                const char c = el[p];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                    const std::size_t st = p++;
                    while (p < el.size() && isIdentChar(el[p])) ++p;
                    const auto tok = std::string_view(el).substr(st, p - st);
                    if (tok.starts_with("grh_") &&
                        writeIdx.hasWriteInOpenRange(std::string(tok), itL->second.stmtIdx, rootStmt)) {
                        return std::nullopt;
                    }
                } else {
                    ++p;
                }
            }
        }
        return itL->second.elems;
    };

    // Helper: parse `baseIdent[<const_expr>]` (supports `<lit>` and `<litA> + <litB>`, e.g. `grh_l_4103328[45 + 2]`)!
    auto parseConstIdxAccess = [](std::string_view sv, std::string_view elemTy) -> std::optional<std::pair<std::string, std::size_t>> {
        sv = unwrapExactTypeCast(sv, elemTy);
        if (sv.empty() || sv.back() != ']') return std::nullopt;
        const auto lb = sv.find('[');
        if (lb == std::string_view::npos || lb + 1 >= sv.size()) return std::nullopt;
        const auto base = trimSv(sv.substr(0, lb));
        if (!isValidIdentSv(base)) return std::nullopt;
        const auto idxSv = trimSv(sv.substr(lb + 1, sv.size() - lb - 2));
        if (auto lit = parseUintLit(idxSv)) {
            return std::make_pair(std::string(base), static_cast<std::size_t>(*lit));
        }
        if (const auto plus = idxSv.find(" + "); plus != std::string_view::npos) {
            const auto a = parseUintLit(idxSv.substr(0, plus));
            const auto b = parseUintLit(idxSv.substr(plus + 3));
            if (a && b) return std::make_pair(std::string(base), static_cast<std::size_t>(*a + *b));
        }
        return std::nullopt;
    };

    // Collect candidate root muxes in ascending statement order.
    std::vector<std::pair<std::size_t, std::string>> roots;
    for (const auto& [v, md] : muxDefs) {
        if (!isSsaArr(v) || isInternalChainLink(v)) continue;
        roots.emplace_back(md.stmtIdx, v);
    }
    std::sort(roots.begin(), roots.end());

    bool anyChanged = false;
    std::unordered_set<std::string> deadVarsAll;

    for (const auto& [rootStmt, rootVar] : roots) {
        if (liveOutsideVars != nullptr && liveOutsideVars->contains(rootVar)) continue;
        const auto& tyInfo = arrDecls[rootVar];
        // Unwind linear priority chain: `cur = cond ? trueLeaf : prevMux`!
        // `stages[0]` has HIGHEST priority (`rootStmt`), ..., `stages[K-1]` has lowest priority, followed by `defaultLeafVar`.
        struct Stage {
            std::size_t stmtIdx = 0;
            std::string muxVar;
            std::string condExpr;
            std::vector<std::string> leafElems;
        };
        std::vector<Stage> stages;
        std::vector<std::string> defaultElems;
        std::string cur = rootVar;
        bool chainOk = true;
        while (true) {
            const auto itM = muxDefs.find(cur);
            if (itM == muxDefs.end()) { chainOk = false; break; }
            const auto& md = itM->second;
            auto tElems = resolveLeafElems(md.trueVar, rootStmt);
            if (!tElems || stages.size() >= 31U) { chainOk = false; break; }

            // Verify `md.condExpr` has zero clobbers between `md.stmtIdx` and `rootStmt`!
            if (md.stmtIdx < rootStmt) {
                std::size_t p = 0;
                while (p < md.condExpr.size()) {
                    const char c = md.condExpr[p];
                    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                        const std::size_t st = p++;
                        while (p < md.condExpr.size() && isIdentChar(md.condExpr[p])) ++p;
                        const auto tok = std::string_view(md.condExpr).substr(st, p - st);
                        if (tok.starts_with("grh_") && writeIdx.hasWriteInOpenRange(std::string(tok), md.stmtIdx, rootStmt)) {
                            chainOk = false;
                            break;
                        }
                    } else {
                        ++p;
                    }
                }
                if (!chainOk) break;
            }

            stages.push_back(Stage{md.stmtIdx, cur, md.condExpr, std::move(*tElems)});
            if (isInternalChainLink(md.falseVar)) {
                cur = md.falseVar;
            } else {
                auto defE = resolveLeafElems(md.falseVar, rootStmt);
                if (!defE) { chainOk = false; break; }
                defaultElems = std::move(*defE);
                break;
            }
        }
        if (!chainOk || stages.empty()) continue;

        // Verify ALL occurrences of `rootVar` after `rootStmt` are strictly `rootVar[<const_col>]` (`0 <= col < len`),
        // and `rootVar` does NOT appear anywhere before `rootStmt` except its declaration!
        std::vector<std::size_t> useStmts;
        std::unordered_set<std::size_t> neededColsSet;
        bool allUsesProjected = true;

        for (std::size_t s = 0; s < stmts.size(); ++s) {
            if (s == rootStmt || stmts[s].code.find(rootVar) == std::string::npos) continue;
            const std::string_view code = stmts[s].code;
            std::size_t pos = 0;
            bool stmtHasProj = false;
            while ((pos = code.find(rootVar, pos)) != std::string_view::npos) {
                const bool leftOk = (pos == 0) || !isIdentChar(code[pos - 1]);
                const std::size_t after = pos + rootVar.size();
                const bool rightOk = (after == code.size()) || !isIdentChar(code[after]);
                if (!leftOk || !rightOk) {
                    pos = after;
                    continue;
                }
                if (s < rootStmt) {
                    // Must ONLY be the declaration `std::array<...> rootVar{};`!
                    const std::string expectedDecl =
                        "std::array<" + tyInfo.elemType + ", " + std::to_string(tyInfo.len) + "> " + rootVar + "{};";
                    if (code.find(expectedDecl) == std::string_view::npos) {
                        allUsesProjected = false;
                        break;
                    }
                    pos = after;
                    continue;
                }
                // Must be followed immediately by `[<colLit>]` (and NOT followed by `=` assignment to `rootVar[col]`)!
                if (after >= code.size() || code[after] != '[') {
                    allUsesProjected = false;
                    break;
                }
                const auto rb = code.find(']', after + 1);
                if (rb == std::string_view::npos) {
                    allUsesProjected = false;
                    break;
                }
                const auto colOpt = parseUintLit(code.substr(after + 1, rb - after - 1));
                if (!colOpt || *colOpt >= tyInfo.len) {
                    allUsesProjected = false;
                    break;
                }
                // Reject if `rootVar[col]` is on LHS of `=` (check next non-space char isn't single `=`)!
                std::size_t nx = rb + 1;
                while (nx < code.size() && (code[nx] == ' ' || code[nx] == '\t')) ++nx;
                if (nx < code.size() && code[nx] == '=' && (nx + 1 >= code.size() || code[nx + 1] != '=')) {
                    allUsesProjected = false;
                    break;
                }
                neededColsSet.insert(static_cast<std::size_t>(*colOpt));
                stmtHasProj = true;
                pos = rb + 1;
            }
            if (!allUsesProjected) break;
            if (stmtHasProj) useStmts.push_back(s);
        }
        if (!allUsesProjected || neededColsSet.empty()) continue;

        std::vector<std::size_t> cols(neededColsSet.begin(), neededColsSet.end());
        std::sort(cols.begin(), cols.end());

        // Materialize scalar projected values `const ElemT grh_ps_amp_<id>_c<col>` at `rootStmt`
        // (eliminating any clobber worry between `rootStmt` and later `useStmts`!) and replace `rootVar[col]`!
        const std::size_t cid = uid++;
        const std::size_t K = stages.size(); // number of conditions (`K + 1` total arms: `0..K-1` + default `K`)
        std::string code;
        code.reserve(512 + cols.size() * 128);

        if (K >= 3U) {
            const std::string winVar = "grh_ps_amw_" + std::to_string(cid);
            code += "const unsigned " + winVar + " = static_cast<unsigned>(__builtin_ctz(";
            for (std::size_t w = 0; w < K; ++w) {
                code += "(static_cast<std::uint32_t>(static_cast<bool>(" + stages[w].condExpr + ")) << " +
                        std::to_string(w) + "U) | ";
            }
            code += "(" + std::to_string(1ULL << K) + "U)));\n";

            for (std::size_t col : cols) {
                const std::string outVar = "grh_ps_amp_" + std::to_string(cid) + "_c" + std::to_string(col);
                // Collect the `K + 1` element expressions for `win = 0 .. K`
                std::vector<std::string> armExprs;
                armExprs.reserve(K + 1U);
                for (std::size_t w = 0; w < K; ++w) armExprs.push_back(stages[w].leafElems[col]);
                armExprs.push_back(defaultElems[col]);

                // Fast Path 1: Check if all `K + 1` arm expressions index the SAME base array `baseArr[off0 + win * stride]`!
                bool isAffineBase = true;
                bool isSameBaseLut = true;
                std::string sharedBase;
                std::vector<std::size_t> idxs;
                idxs.reserve(K + 1U);
                for (std::size_t w = 0; w <= K; ++w) {
                    auto acc = parseConstIdxAccess(armExprs[w], tyInfo.elemType);
                    if (!acc || acc->second >= 65536U) {
                        isAffineBase = false;
                        isSameBaseLut = false;
                        break;
                    }
                    if (w == 0) sharedBase = acc->first;
                    else if (acc->first != sharedBase) {
                        isAffineBase = false;
                        isSameBaseLut = false;
                        break;
                    }
                    idxs.push_back(acc->second);
                }
                std::ptrdiff_t stride = 0;
                if (isAffineBase) {
                    stride = static_cast<std::ptrdiff_t>(idxs[1]) - static_cast<std::ptrdiff_t>(idxs[0]);
                    for (std::size_t w = 2; w <= K; ++w) {
                        if (static_cast<std::ptrdiff_t>(idxs[w]) - static_cast<std::ptrdiff_t>(idxs[w - 1]) != stride) {
                            isAffineBase = false;
                            break;
                        }
                    }
                }

                if (isAffineBase && stride >= 0) {
                    code += "const " + tyInfo.elemType + " " + outVar + " = static_cast<" + tyInfo.elemType + ">(" +
                            sharedBase + "[" + std::to_string(idxs[0]) + "U + " + winVar + " * " +
                            std::to_string(static_cast<std::size_t>(stride)) + "U]);\n";
                } else if (isSameBaseLut) {
                    const std::string offTbl = "kGrhPsOff_" + std::to_string(cid) + "_" + std::to_string(col);
                    code += "static constexpr std::uint16_t " + offTbl + "[" + std::to_string(K + 1U) + "] = {";
                    for (std::size_t w = 0; w <= K; ++w) {
                        if (w) code += ",";
                        code += std::to_string(idxs[w]) + "U";
                    }
                    code += "};\n";
                    code += "const " + tyInfo.elemType + " " + outVar + " = static_cast<" + tyInfo.elemType + ">(" +
                            sharedBase + "[" + offTbl + "[" + winVar + "]]);\n";
                } else {
                    const std::string lutVar = "grh_ps_lut_" + std::to_string(cid) + "_" + std::to_string(col);
                    code += "const " + tyInfo.elemType + " " + lutVar + "[" + std::to_string(K + 1U) + "] = {";
                    for (std::size_t w = 0; w <= K; ++w) {
                        if (w) code += ",";
                        code += "static_cast<" + tyInfo.elemType + ">(" + armExprs[w] + ")";
                    }
                    code += "};\n";
                    code += "const " + tyInfo.elemType + " " + outVar + " = " + lutVar + "[" + winVar + "];\n";
                }
            }
        } else {
            // `K == 1` or `K == 2`: emit direct scalar ternary!
            for (std::size_t col : cols) {
                const std::string outVar = "grh_ps_amp_" + std::to_string(cid) + "_c" + std::to_string(col);
                std::string expr = "static_cast<" + tyInfo.elemType + ">(" + defaultElems[col] + ")";
                for (std::size_t w = K; w > 0; --w) {
                    expr = "(static_cast<bool>(" + stages[w - 1].condExpr + ") ? static_cast<" + tyInfo.elemType +
                           ">(" + stages[w - 1].leafElems[col] + ") : " + expr + ")";
                }
                code += "const " + tyInfo.elemType + " " + outVar + " = " + expr + ";\n";
            }
        }

        // Replace `rootVar[col]` in all `useStmts`!
        for (std::size_t s : useStmts) {
            for (std::size_t col : cols) {
                const std::string needle = rootVar + "[" + std::to_string(col) + "]";
                const std::string repl = "grh_ps_amp_" + std::to_string(cid) + "_c" + std::to_string(col);
                std::size_t pos = 0;
                while ((pos = stmts[s].code.find(needle, pos)) != std::string::npos) {
                    const bool leftOk = (pos == 0) || !isIdentChar(stmts[s].code[pos - 1]);
                    if (leftOk) {
                        stmts[s].code.replace(pos, needle.size(), repl);
                        pos += repl.size();
                    } else {
                        pos += needle.size();
                    }
                }
            }
        }

        // Clear all intermediate mux statements `stages[1 .. K-1]` and replace `rootStmt` (`stages[0]`)!
        stmts[rootStmt].code = std::move(code);
        deadVarsAll.insert(rootVar);
        for (std::size_t w = 1; w < K; ++w) {
            stmts[stages[w].stmtIdx].code.clear();
            stmts[stages[w].stmtIdx].origin.reset();
            deadVarsAll.insert(stages[w].muxVar);
        }
        ++stats.p15ArrayMuxChains;
        stats.p15ArrayMuxArraysElim += K;
        anyChanged = true;
    }

    if (!anyChanged) return false;

    // Post-sweep: remove any `leafDefs` (and `copyAliases`) whose `std::array` LHS variable now has ZERO remaining uses!
    for (int pass = 0; pass < 2; ++pass) {
        const auto live = countAllIdentsP13(stmts);
        bool sweptLeaf = false;
        for (const auto& [v, ld] : leafDefs) {
            if (!isSsaArr(v) || stmts[ld.stmtIdx].code.empty()) continue;
            if (liveOutsideVars != nullptr && liveOutsideVars->contains(v)) continue;
            const auto it = live.find(v);
            const std::size_t maxDead = 1U + (arrDecls.contains(v) ? 1U : 0U);
            if (it != live.end() && it->second <= maxDead) {
                stmts[ld.stmtIdx].code.clear();
                stmts[ld.stmtIdx].origin.reset();
                deadVarsAll.insert(v);
                ++stats.p15ArrayMuxArraysElim;
                sweptLeaf = true;
            }
        }
        for (const auto& [v, ca] : copyAliases) {
            if (!isSsaArr(v) || stmts[ca.second].code.empty()) continue;
            if (liveOutsideVars != nullptr && liveOutsideVars->contains(v)) continue;
            const auto it = live.find(v);
            const std::size_t maxDead = 1U + (arrDecls.contains(v) ? 1U : 0U);
            if (it != live.end() && it->second <= maxDead) {
                stmts[ca.second].code.clear();
                stmts[ca.second].origin.reset();
                deadVarsAll.insert(v);
                ++stats.p15ArrayMuxArraysElim;
                sweptLeaf = true;
            }
        }
        if (!sweptLeaf) break;
    }

    std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    if (allowDeclSweep) sweepDeadLocalDecls(stmts, deadVarsAll);
    return true;
}

// =============================================================================
// ENGINE 2B (P15E-2b): Scalar Linear Priority-Mux Tree Balancing &
//                      `__builtin_unpredictable` Strip
//   Restructures `K >= 4`-stage linear scalar priority mux chains
//   (e.g. 18-stage `__builtin_unpredictable` `uint32_t` chains in `45185` = 2,791 t/c)
//   into `O(log2 K)` balanced binary `(hasMatch, val)` trees!
// =============================================================================

struct ScalarMuxStage {
    std::size_t stmtIdx = 0;
    std::string lhsVar;
    std::string scalarType;
    std::uint64_t outMask = ~0ULL;
    bool hasOutMask = false;
    std::string condExpr;
    std::string trueExpr;
    std::string falseExpr;
};

inline bool isSafeUnconditionalScalarExpr(std::string_view sv) noexcept {
    if (!p8_detail::isPureSimpleExpr(sv)) return false;
    // Never hoist division/modulo/shift-UB/indexing/pointer ops out of a conditional arm.
    for (std::size_t i = 0; i < sv.size(); ++i) {
        const char c = sv[i];
        if (c == '/' || c == '%' || c == '[' || c == ']') return false;
        if (c == '<' && i + 1 < sv.size() && sv[i + 1] == '<') return false;
        if (c == '>' && i + 1 < sv.size() && sv[i + 1] == '>') return false;
        if (c == '-' && i + 1 < sv.size() && sv[i + 1] == '>') return false;
    }
    return true;
}

inline std::optional<ScalarMuxStage> parseScalarUnpredMuxStmt(const emit::ModelStatement& st, std::size_t stmtIdx) {
    if (st.code.find(" ? ") == std::string::npos) return std::nullopt;
    const auto lines = splitLinesTrimmed(st.code);
    if (lines.size() != 1) return std::nullopt;
    std::string_view lhs, rhs;
    if (!parseSimpleAssign(lines[0], lhs, rhs) || !isValidIdentSv(lhs)) return std::nullopt;
    if (!rhs.starts_with("static_cast<std::uint") || rhs.back() != ')') return std::nullopt;
    const auto gt = rhs.find(">(");
    if (gt == std::string_view::npos) return std::nullopt;
    const auto ty = trimSv(rhs.substr(12, gt - 12));
    if (ty != "std::uint8_t" && ty != "std::uint16_t" && ty != "std::uint32_t" && ty != "std::uint64_t")
        return std::nullopt;

    auto inner = stripOuterParens(rhs.substr(gt + 2, rhs.size() - gt - 3));
    bool hasMask = false;
    std::uint64_t maskVal = ~0ULL;
    if (const auto amp = findTopLevelSep(inner, " & ", /*fromRight=*/true); amp != std::string_view::npos) {
        if (auto m = parseUintLit(stripOuterParens(inner.substr(amp + 3)))) {
            hasMask = true;
            maskVal = *m;
            inner = stripOuterParens(inner.substr(0, amp));
        }
    }

    const auto qPos = findTopLevelSep(inner, " ? ");
    if (qPos == std::string_view::npos) return std::nullopt;
    const auto cPos = findTopLevelSep(inner.substr(qPos + 3), " : ");
    if (cPos == std::string_view::npos) return std::nullopt;

    auto condSv = stripOuterParens(inner.substr(0, qPos));
    if (condSv.starts_with("__builtin_unpredictable(") && condSv.back() == ')') {
        condSv = stripOuterParens(condSv.substr(24, condSv.size() - 25));
    }
    const auto tSv = stripOuterParens(inner.substr(qPos + 3, cPos));
    const auto fSv = stripOuterParens(inner.substr(qPos + 3 + cPos + 3));
    if (!p8_detail::isPureSimpleExpr(condSv) || !isSafeUnconditionalScalarExpr(tSv) || !isSafeUnconditionalScalarExpr(fSv))
        return std::nullopt;

    return ScalarMuxStage{
        stmtIdx, std::string(lhs), std::string(ty), maskVal, hasMask,
        std::string(condSv), std::string(tSv), std::string(fSv)};
}

inline bool runScalarPriorityMuxBalancePass(std::vector<emit::ModelStatement>& stmts,
                                            ArrayLoopOptStats& stats,
                                            std::size_t& uid,
                                            bool allowDeclSweep = true,
                                            const std::unordered_set<std::string>* liveOutsideVars = nullptr) {
    if (!core::generationFlag("progsynth-p15-pla", true)) return false;
    if (stmts.size() < 6) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentsP13(stmts);

    std::unordered_set<std::string> scalarDecls;
    for (const auto& st : stmts) {
        if (st.code.find("std::uint") == std::string::npos) continue;
        for (const auto ln : splitLinesTrimmed(st.code)) {
            if (ln.starts_with("std::uint") && ln.ends_with("{};")) {
                const auto sp = ln.find(' ');
                if (sp != std::string_view::npos) {
                    const auto v = trimSv(ln.substr(sp + 1, ln.size() - sp - 4));
                    if (isValidIdentSv(v)) scalarDecls.insert(std::string(v));
                }
            }
        }
    }

    bool anyChanged = false;
    std::unordered_set<std::string> deadVarsAll;

    std::size_t i = 0;
    while (i < stmts.size()) {
        if (stmts[i].code.empty()) { ++i; continue; }
        auto s0 = parseScalarUnpredMuxStmt(stmts[i], i);
        if (!s0) { ++i; continue; }

        const int d0 = depths[i];
        std::vector<ScalarMuxStage> chain;
        chain.push_back(std::move(*s0));

        std::size_t j = i + 1;
        while (j < stmts.size() && chain.size() < 64U) {
            if (stmts[j].code.empty()) { ++j; continue; }
            if (depths[j] != d0) break;
            auto sn = parseScalarUnpredMuxStmt(stmts[j], j);
            if (!sn) break;
            const auto& prev = chain.back();
            // Require `prev.lhsVar` to be the single-use `falseExpr` of `sn` with identical type & mask!
            if (sn->falseExpr != prev.lhsVar || sn->scalarType != prev.scalarType ||
                sn->hasOutMask != prev.hasOutMask || sn->outMask != prev.outMask)
                break;
            if (liveOutsideVars != nullptr && liveOutsideVars->contains(prev.lhsVar)) break;
            const std::size_t expectedUses = 2U + (scalarDecls.contains(prev.lhsVar) ? 1U : 0U);
            const auto itCnt = idCounts.find(prev.lhsVar);
            if (itCnt == idCounts.end() || itCnt->second != expectedUses) break;
            // Ensure `sn->condExpr` and `sn->trueExpr` don't also reference `prev.lhsVar`!
            if (sn->condExpr.find(prev.lhsVar) != std::string::npos ||
                sn->trueExpr.find(prev.lhsVar) != std::string::npos)
                break;
            chain.push_back(std::move(*sn));
            ++j;
        }

        if (chain.size() < 4U) {
            i = chain.back().stmtIdx + 1;
            continue;
        }

        // `chain[K-1]` has HIGHEST priority, ..., `chain[0]` has lowest priority + `chain[0].falseExpr` default!
        // Build `O(log2 K)` balanced binary `(hasMatch, val)` tree!
        const std::size_t K = chain.size();
        const auto& top = chain.back();
        const std::size_t tid = uid++;
        std::size_t nodeCounter = 0;

        auto maskWrap = [&](const std::string& expr) -> std::string {
            if (!top.hasOutMask) {
                return "static_cast<" + top.scalarType + ">(" + expr + ")";
            }
            return "static_cast<" + top.scalarType + ">((" + expr + ") & " + std::to_string(top.outMask) + "ULL)";
        };

        std::string code;
        code.reserve(256 + K * 140);
        code += "{\n";

        // Priority-ordered list: `p = 0` is `chain[K - 1]` (highest priority), ..., `p = K - 1` is `chain[0]`!
        auto emitTree = [&](auto& self, std::size_t lo, std::size_t hi, bool includeDefault)
            -> std::pair<std::string, std::string> {
            if (lo == hi) {
                const auto& stg = chain[K - 1U - lo];
                const std::size_t nid = nodeCounter++;
                const std::string cVar = "grh_ps_pmc_" + std::to_string(tid) + "_" + std::to_string(nid);
                const std::string vVar = "grh_ps_pmv_" + std::to_string(tid) + "_" + std::to_string(nid);
                code += "const bool " + cVar + " = static_cast<bool>(" + stg.condExpr + ");\n";
                if (includeDefault) {
                    code += "const " + top.scalarType + " " + vVar + " = " + cVar + " ? " +
                            maskWrap(stg.trueExpr) + " : " + maskWrap(stg.falseExpr) + ";\n";
                    return {"true", vVar};
                }
                code += "const " + top.scalarType + " " + vVar + " = " + maskWrap(stg.trueExpr) + ";\n";
                return {cVar, vVar};
            }
            const std::size_t mid = lo + (hi - lo) / 2U;
            auto [cHi, vHi] = self(self, lo, mid, false);
            auto [cLo, vLo] = self(self, mid + 1U, hi, includeDefault);
            const std::size_t nid = nodeCounter++;
            const std::string vVar = "grh_ps_pmv_" + std::to_string(tid) + "_" + std::to_string(nid);
            code += "const " + top.scalarType + " " + vVar + " = " + cHi + " ? " + vHi + " : " + vLo + ";\n";
            if (includeDefault) {
                return {"true", vVar};
            }
            const std::string cVar = "grh_ps_pmc_" + std::to_string(tid) + "_" + std::to_string(nid);
            code += "const bool " + cVar + " = static_cast<bool>(static_cast<unsigned>(" + cHi +
                    ") | static_cast<unsigned>(" + cLo + "));\n";
            return {cVar, vVar};
        };

        auto [finalC, finalV] = emitTree(emitTree, 0U, K - 1U, /*includeDefault=*/true);
        (void)finalC;
        code += top.lhsVar + " = " + finalV + ";\n";
        code += "}\n";

        const std::size_t firstPos = chain.front().stmtIdx;
        const std::size_t lastPos = chain.back().stmtIdx;
        auto merged = mergeStmtOrigins(stmts, firstPos, lastPos);
        stmts[lastPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t k = 0; k + 1 < K; ++k) {
            stmts[chain[k].stmtIdx].code.clear();
            stmts[chain[k].stmtIdx].origin.reset();
            deadVarsAll.insert(chain[k].lhsVar);
        }

        ++stats.p15ScalarPrioTrees;
        stats.p15ScalarPrioStages += K;
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
        if (allowDeclSweep) sweepDeadLocalDecls(stmts, deadVarsAll);
    }
    return anyChanged;
}

// =============================================================================
// ENGINE 2C (P15E-2c): SSA-Resolved Piecewise SSE2/SSSE3 Wide Bit-Pack
//   Resolves `grh_l_* = static_cast<std::uint8_t>(arr[idx]);` SSA loads inside
//   `_BitInt(128..4096)` `word |= static_cast<std::uint64_t>(...) << k;` assembly
//   blocks (e.g. 256-bit reverse shadow bit-packs in `51737` / `48429` / `36372`),
//   vectorizing every `>= 16`-byte forward/reverse contiguous sub-run via pure-VEX
//   SSE2/SSSE3 `pshufb128` + `pmovmskb128` (with exact `(v & 0xFE) == 0` non-canonical
//   `0..255` soundness fallback!) and sweeping dead `grh_l_*` load statements!
// =============================================================================

inline bool runPiecewiseBitPackPass(std::vector<emit::ModelStatement>& stmts,
                                    ArrayLoopOptStats& stats,
                                    std::size_t& uid,
                                    bool allowDeclSweep = true) {
    if (!core::generationFlag("progsynth-p15-pla", true)) return false;
    if (stmts.size() < 16) return false;

    bool hasBitPackStmt = false;
    for (const auto& st : stmts) {
        if (st.code.find("_word |= static_cast<std::uint64_t>(") != std::string::npos &&
            st.code.find("unsigned _BitInt(") != std::string::npos) {
            hasBitPackStmt = true;
            break;
        }
    }
    if (!hasBitPackStmt) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentsP13(stmts);
    P13WriteIndex writeIdx;
    writeIdx.build(stmts);

    struct U8LoadDef {
        std::size_t stmtIdx = 0;
        IndexedArrayRef ref;
    };
    std::unordered_map<std::string, U8LoadDef> u8Loads;
    std::unordered_map<std::string, std::size_t> defCount;
    std::unordered_set<std::string> u8Decls;

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        const auto lines = splitLinesTrimmed(stmts[i].code);
        for (const auto ln : lines) {
            if (ln.starts_with("std::uint8_t ") && ln.ends_with("{};")) {
                const auto v = trimSv(ln.substr(13, ln.size() - 16));
                if (isValidIdentSv(v)) u8Decls.insert(std::string(v));
            }
        }
        if (depths[i] != 0 || lines.size() != 1) continue;
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(lines[0], lhs, rhs) || !isValidIdentSv(lhs)) continue;
        ++defCount[std::string(lhs)];
        constexpr std::string_view kCast = "static_cast<std::uint8_t>(";
        if (rhs.starts_with(kCast) && rhs.ends_with(")")) {
            const auto inner = stripOuterParens(rhs.substr(kCast.size(), rhs.size() - kCast.size() - 1));
            if (auto r = parseP13ArrayRef(inner, /*allowFrame=*/true, /*allow2D=*/true)) {
                u8Loads[std::string(lhs)] = U8LoadDef{i, std::move(*r)};
            }
        }
    }

    bool anyChanged = false;
    std::unordered_set<std::string> deadVarsAll;
    std::unordered_map<std::string, std::size_t> replacedLoadUses;

    for (std::size_t sIdx = 0; sIdx < stmts.size(); ++sIdx) {
        if (depths[sIdx] != 0) continue;
        auto& st = stmts[sIdx];
        if (st.code.find("_word |= static_cast<std::uint64_t>(") == std::string::npos ||
            st.code.find("unsigned _BitInt(") == std::string::npos)
            continue;

        const auto lines = splitLinesTrimmed(st.code);
        if (lines.size() < 70) continue;

        std::size_t declLine = SIZE_MAX;
        std::uint64_t asmBits = 0;
        std::string asmName;
        for (std::size_t l = 0; l + 2 < lines.size(); ++l) {
            if (lines[l].starts_with("unsigned _BitInt(") && lines[l].ends_with(" = 0;")) {
                const auto rp = lines[l].find(") ");
                if (rp != std::string_view::npos) {
                    if (auto w = parseUintLit(lines[l].substr(17, rp - 17))) {
                        const auto nm = trimSv(lines[l].substr(rp + 2, lines[l].size() - rp - 7));
                        const std::string expectWord = "std::uint64_t " + std::string(nm) + "_word = 0;";
                        if (nm.starts_with("grh_c_assembly_") && lines[l + 1] == expectWord) {
                            declLine = l;
                            asmBits = *w;
                            asmName = std::string(nm);
                            break;
                        }
                    }
                }
            }
        }
        if (declLine == SIZE_MAX || asmBits < 64ULL || (asmBits % 64ULL) != 0ULL) continue;
        const std::size_t numWords = static_cast<std::size_t>(asmBits / 64ULL);

        const std::string wordVar = asmName + "_word";
        const std::string wordOrPfx = wordVar + " |= static_cast<std::uint64_t>(";
        const std::string wordResetLine = wordVar + " = 0;";
        const std::string asmOrPfx = asmName + " |= static_cast<unsigned _BitInt(" + std::to_string(asmBits) + ")>(";

        struct BitSrc {
            std::string rawExpr;
            std::optional<IndexedArrayRef> resolvedRef;
            std::string ssaLoadVar;
            bool narrowedU8 = false;
        };
        struct WordBlock {
            std::array<BitSrc, 64> bits;
            std::string flushLine;
            bool hasResetAfter = false;
        };

        std::vector<WordBlock> words(numWords);
        std::size_t cur = declLine + 2;
        bool parsedOk = true;
        std::size_t vecSubRunsFound = 0;

        for (std::size_t w = 0; w < numWords; ++w) {
            if (cur + 65 > lines.size()) { parsedOk = false; break; }
            for (unsigned k = 0; k < 64U; ++k) {
                auto ln = lines[cur + k];
                if (!ln.starts_with(wordOrPfx)) { parsedOk = false; break; }
                const std::string sfx = ") << " + std::to_string(k) + ";";
                if (!ln.ends_with(sfx)) { parsedOk = false; break; }
                const auto arg = trimSv(ln.substr(wordOrPfx.size(), ln.size() - wordOrPfx.size() - sfx.size()));
                BitSrc bs;
                bs.rawExpr = std::string(arg);
                if (auto directRef = parseP13ArrayRef(arg, /*allowFrame=*/true, /*allow2D=*/true)) {
                    bs.resolvedRef = std::move(*directRef);
                } else if (isValidIdentSv(arg)) {
                    const std::string v(arg);
                    const auto itL = u8Loads.find(v);
                    if (itL != u8Loads.end() && defCount[v] == 1U && itL->second.stmtIdx < sIdx &&
                        !writeIdx.hasWriteInOpenRange(itL->second.ref.prefix, itL->second.stmtIdx, sIdx)) {
                        bs.resolvedRef = itL->second.ref;
                        bs.ssaLoadVar = v;
                        bs.narrowedU8 = true;
                    }
                }
                words[w].bits[k] = std::move(bs);
            }
            if (!parsedOk) break;
            cur += 64;
            if (!lines[cur].starts_with(asmOrPfx)) { parsedOk = false; break; }
            words[w].flushLine = std::string(lines[cur++]);
            if (w + 1 < numWords) {
                if (cur >= lines.size() || lines[cur] != wordResetLine) { parsedOk = false; break; }
                words[w].hasResetAfter = true;
                ++cur;
            }
        }
        if (!parsedOk) continue;

        // Count `>= 16`-bit contiguous forward/reverse sub-runs across `words`!
        auto findRunLen = [&](const WordBlock& wb, unsigned k0, int& outStep) -> unsigned {
            outStep = 0;
            if (!wb.bits[k0].resolvedRef || k0 + 1 >= 64U || !wb.bits[k0 + 1].resolvedRef) return 1U;
            const auto& r0 = *wb.bits[k0].resolvedRef;
            const auto& r1 = *wb.bits[k0 + 1].resolvedRef;
            if (r1.prefix != r0.prefix) return 1U;
            int step = 0;
            if (r1.index == r0.index + 1U) step = 1;
            else if (r0.index > 0 && r1.index + 1U == r0.index) step = -1;
            else return 1U;
            unsigned len = 2U;
            while (k0 + len < 64U && wb.bits[k0 + len].resolvedRef) {
                const auto& rn = *wb.bits[k0 + len].resolvedRef;
                if (rn.prefix != r0.prefix) break;
                if (step == 1 && rn.index != r0.index + len) break;
                if (step == -1 && (r0.index < len || rn.index != r0.index - len)) break;
                ++len;
            }
            outStep = step;
            return len;
        };

        for (std::size_t w = 0; w < numWords; ++w) {
            unsigned k = 0;
            while (k < 64U) {
                int step = 0;
                const unsigned rLen = findRunLen(words[w], k, step);
                if (rLen >= 16U) {
                    vecSubRunsFound += (rLen / 16U);
                    k += (rLen / 16U) * 16U;
                } else {
                    ++k;
                }
            }
        }
        if (vecSubRunsFound == 0U) continue;

        // Emit piecewise SSE2/SSSE3 16-byte bit-pack chunks (`0` EVEX, 100% `0..255` non-canonical exact)!
        const std::size_t pid = uid++;
        std::string rebuilt;
        rebuilt.reserve(st.code.size());
        for (std::size_t l = 0; l <= declLine + 1; ++l) {
            rebuilt.append(lines[l]);
            rebuilt.push_back('\n');
        }
        rebuilt += "{\n";
        rebuilt += "using V16 = std::uint8_t __attribute__((vector_size(16)));\n";
        rebuilt += "using S16 = char __attribute__((vector_size(16)));\n";
        rebuilt += "[[maybe_unused]] const V16 grh_ps_bp_z{};\n";
        rebuilt += "[[maybe_unused]] const S16 grh_ps_bp_rev = {15,14,13,12,11,10,9,8,7,6,5,4,3,2,1,0};\n";

        for (std::size_t w = 0; w < numWords; ++w) {
            unsigned k = 0;
            while (k < 64U) {
                int step = 0;
                const unsigned rLen = findRunLen(words[w], k, step);
                if (rLen >= 16U) {
                    const unsigned chunks = rLen / 16U;
                    for (unsigned c = 0; c < chunks; ++c) {
                        const unsigned kBase = k + c * 16U;
                        const auto& rStart = *words[w].bits[kBase].resolvedRef;
                        const std::size_t loIdx = (step == 1) ? rStart.index : (rStart.index - 15U);
                        const std::string ptrExpr = "&" + rStart.prefix + "[" + std::to_string(loIdx) + "]";
                        rebuilt += "{\n";
                        rebuilt += "if constexpr (sizeof(" + rStart.prefix + "[0]) == 1U) {\n";
                        rebuilt += "#if defined(__SSSE3__)\n";
                        rebuilt += "V16 v; __builtin_memcpy(&v, " + ptrExpr + ", 16U);\n";
                        rebuilt += "const V16 vhi = v & static_cast<std::uint8_t>(0xFEU);\n";
                        rebuilt += "if (__builtin_expect(__builtin_ia32_pmovmskb128(__builtin_bit_cast(S16, static_cast<V16>(vhi == grh_ps_bp_z))) == 0xFFFF, 1)) {\n";
                        if (step == -1) {
                            rebuilt += "v = __builtin_bit_cast(V16, __builtin_ia32_pshufb128(__builtin_bit_cast(S16, v), grh_ps_bp_rev));\n";
                        }
                        rebuilt += "const V16 vlsb = static_cast<V16>(v << 7);\n";
                        rebuilt += wordVar + " |= (static_cast<std::uint64_t>(static_cast<std::uint16_t>("
                                   "__builtin_ia32_pmovmskb128(__builtin_bit_cast(S16, vlsb)))) << " +
                                   std::to_string(kBase) + "U);\n";
                        rebuilt += "} else {\n";
                        rebuilt += "const auto* const p = " + ptrExpr + ";\n";
                        rebuilt += "for (unsigned q = 0; q < 16U; ++q) " + wordVar +
                                   " |= (static_cast<std::uint64_t>(p[" +
                                   std::string(step == -1 ? "15U - q" : "q") + "]) << (" +
                                   std::to_string(kBase) + "U + q));\n";
                        rebuilt += "}\n";
                        rebuilt += "#else\n";
                        rebuilt += "const auto* const p = " + ptrExpr + ";\n";
                        rebuilt += "for (unsigned q = 0; q < 16U; ++q) " + wordVar +
                                   " |= (static_cast<std::uint64_t>(p[" +
                                   std::string(step == -1 ? "15U - q" : "q") + "]) << (" +
                                   std::to_string(kBase) + "U + q));\n";
                        rebuilt += "#endif\n";
                        rebuilt += "} else {\n";
                        for (unsigned q = 0; q < 16U; ++q) {
                            const std::string elem = rStart.prefix + "[" +
                                std::to_string(step == 1 ? (rStart.index + q) : (rStart.index - q)) + "]";
                            const std::string valExpr = words[w].bits[kBase + q].narrowedU8
                                ? ("static_cast<std::uint8_t>(" + elem + ")")
                                : elem;
                            rebuilt += wordVar + " |= static_cast<std::uint64_t>(" + valExpr +
                                       ") << " + std::to_string(kBase + q) + "U;\n";
                        }
                        rebuilt += "}\n}\n";

                        for (unsigned q = 0; q < 16U; ++q) {
                            const auto& lv = words[w].bits[kBase + q].ssaLoadVar;
                            if (!lv.empty()) ++replacedLoadUses[lv];
                        }
                    }
                    k += chunks * 16U;
                } else {
                    rebuilt += wordVar + " |= static_cast<std::uint64_t>(" + words[w].bits[k].rawExpr +
                               ") << " + std::to_string(k) + ";\n";
                    ++k;
                }
            }
            rebuilt += words[w].flushLine + "\n";
            if (words[w].hasResetAfter) rebuilt += wordResetLine + "\n";
        }
        rebuilt += "}\n";
        (void)pid;
        for (std::size_t l = cur; l < lines.size(); ++l) {
            rebuilt.append(lines[l]);
            rebuilt.push_back('\n');
        }
        st.code = std::move(rebuilt);
        stats.p15PiecewisePackRuns += vecSubRunsFound;
        stats.p15PiecewisePackWords += numWords;
        anyChanged = true;
    }

    if (!anyChanged) return false;

    // Delete any `u8Loads` SSA load statements whose EVERY read was replaced by our vector `memcpy`!
    const auto liveAfter = countAllIdentsP13(stmts);
    for (const auto& [v, repCnt] : replacedLoadUses) {
        (void)repCnt;
        const auto itL = u8Loads.find(v);
        if (itL == u8Loads.end() || defCount[v] != 1U) continue;
        const std::size_t declCnt = u8Decls.contains(v) ? 1U : 0U;
        const auto itCnt = liveAfter.find(v);
        if (itCnt != liveAfter.end() && itCnt->second == 1U + declCnt) {
            stmts[itL->second.stmtIdx].code.clear();
            stmts[itL->second.stmtIdx].origin.reset();
            deadVarsAll.insert(v);
        }
    }
    std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
    if (allowDeclSweep) sweepDeadLocalDecls(stmts, deadVarsAll);
    return true;
}

// =============================================================================
// ENGINE 3B (P15E-3b): Isomorphic Multi-Record Byte-DAG SLP Vectorizer
//   Vectorizes `N >= 16` consecutive isomorphic `K`-statement (`4 <= K <= 32`)
//   `std::uint8_t` bit-plane micro-DAGs (e.g. 238 x 21-line encoders feeding
//   `Pack72` in `compute_node_63710_segment_0/1` = 4,441 t/c on 96T & `47298`
//   = 3,878 t/c on 32T) into 32-lane pure-VEX AVX2 (`vector_size(32)`) kernels!
// =============================================================================

struct SlpU8Op {
    enum class Kind {
        OrShlList,       // `|` of 1..8 `((operand_j & mask_j) << sh_j)` terms (includes Copy, Mask, ShlConst, ArrayLoad!)
        U16OrNzProducer, // `uint16_t((uint32_t(x) << s0) | (uint32_t(y) << s1))` (`s <= 8`, ONLY valid if sole consumer is `NeZeroShl` -> `x | y`!)
        ShrConst,        // `x >> sh` (`1 <= sh <= 7`)
        And2,            // `x & y` or `x & const`
        Xor2,            // `x ^ y` or `x ^ const`
        NotMask,         // `(~x) & mask`
        NeZeroShl,       // `((x != 0) << sh)` (`0 <= sh <= 7`)
        EqConst,         // `x == const` (`0 <= const <= 255`)
        BroadcastNzMask  // `xorC ^ ((0 - uint32_t(x != 0)) & andC)`
    };
    Kind kind = Kind::OrShlList;
    std::uint8_t numArgs = 0;
    std::array<std::string, 8> args;
    std::array<std::uint8_t, 8> shifts{};
    std::array<std::uint8_t, 8> masks{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    std::uint8_t immA = 0;
    std::uint8_t immB = 0;
    bool isU16Lhs = false;
    std::string lhsVar;
};

inline bool isValidSlpLeafArg(std::string_view sv) {
    if (isValidIdentSv(sv)) return true;
    return parseP13ArrayRef(sv, /*allowFrame=*/true, /*allow2D=*/true).has_value();
}

inline std::optional<SlpU8Op> parseSlpU8Stmt(const emit::ModelStatement& st) {
    if (st.code.find("static_cast<std::uint") == std::string::npos) return std::nullopt;
    const auto lines = splitLinesTrimmed(st.code);
    if (lines.size() != 1) return std::nullopt;
    std::string_view lhs, rhs;
    if (!parseSimpleAssign(lines[0], lhs, rhs) || !isValidIdentSv(lhs) ||
        !(lhs.starts_with("grh_l_") || lhs.starts_with("grh_load_")))
        return std::nullopt;

    constexpr std::string_view kU8  = "static_cast<std::uint8_t>(";
    constexpr std::string_view kU16 = "static_cast<std::uint16_t>(";
    bool isU16 = false;
    std::string_view body;
    if (rhs.starts_with(kU8) && rhs.back() == ')') {
        body = stripOuterParens(rhs.substr(kU8.size(), rhs.size() - kU8.size() - 1));
    } else if (rhs.starts_with(kU16) && rhs.back() == ')') {
        isU16 = true;
        body = stripOuterParens(rhs.substr(kU16.size(), rhs.size() - kU16.size() - 1));
    } else {
        return std::nullopt;
    }

    if (body.find('?') != std::string_view::npos) return std::nullopt;

    SlpU8Op op;
    op.lhsVar = std::string(lhs);
    op.isU16Lhs = isU16;

    // Helper for `!= 0` operands: NEVER unwrap any `static_cast<...>` around an array expression
    // (where a narrowing cast like `static_cast<uint8_t>(arr16[i]) != 0` would change semantics);
    // only unwrap widening `uint32_t`/`uint64_t` casts around pure local identifiers!
    auto unwrapSafeNzArg = [](std::string_view sv) -> std::string_view {
        sv = stripOuterParens(sv);
        if (sv.starts_with("static_cast<") && sv.back() == ')') {
            const auto gt = sv.find(">(");
            if (gt != std::string_view::npos) {
                const auto ty = trimSv(sv.substr(12, gt - 12));
                if (ty == "std::uint32_t" || ty == "uint32_t" ||
                    ty == "std::uint64_t" || ty == "uint64_t") {
                    int depth = 0;
                    bool wrapsAll = true;
                    for (std::size_t i = gt + 1; i + 1 < sv.size(); ++i) {
                        if (sv[i] == '(') ++depth;
                        else if (sv[i] == ')') {
                            --depth;
                            if (depth == 0) { wrapsAll = false; break; }
                        }
                    }
                    if (wrapsAll) {
                        const auto inner = stripOuterParens(sv.substr(gt + 2, sv.size() - gt - 3));
                        if (isValidIdentSv(inner)) return inner;
                    }
                }
            }
        }
        return sv;
    };

    if (isU16) {
        // Only support `uint16_t(((uint32_t(a) << s0) | (uint32_t(b) << s1) ...))` with `0 <= s_k <= 8`
        // (sound iff `buildDagSignature` certifies all inputs are `uint8_t` and its ONLY consumer is `NeZeroShl`!).
        const auto parts = splitTopLevelSepList(body, " | ");
        if (parts.empty() || parts.size() > 8U) return std::nullopt;
        op.kind = SlpU8Op::Kind::U16OrNzProducer;
        op.numArgs = static_cast<std::uint8_t>(parts.size());
        for (std::size_t k = 0; k < parts.size(); ++k) {
            auto p = stripOuterParens(parts[k]);
            if (const auto sp = findTopLevelSep(p, " << "); sp != std::string_view::npos) {
                auto shOpt = parseUintLit(stripOuterParens(p.substr(sp + 4)));
                if (!shOpt || *shOpt > 8ULL) return std::nullopt;
                op.shifts[k] = static_cast<std::uint8_t>(*shOpt);
                p = p.substr(0, sp);
            }
            p = unwrapUintCast(p);
            if (!isValidSlpLeafArg(p)) return std::nullopt;
            op.args[k] = std::string(p);
        }
        return op;
    }

    // 1. Check `BroadcastNzMask`: `<xorLit> ^ ((0 - static_cast<std::uint32_t>((<x> != 0))) & <andLit>)`
    if (const auto xp = findTopLevelSep(body, " ^ "); xp != std::string_view::npos) {
        if (auto xorOpt = parseUintLit(stripOuterParens(body.substr(0, xp)))) {
            auto rPart = stripOuterParens(body.substr(xp + 3));
            if (const auto ap = findTopLevelSep(rPart, " & "); ap != std::string_view::npos) {
                if (auto andOpt = parseUintLit(stripOuterParens(rPart.substr(ap + 3)))) {
                    auto negPart = stripOuterParens(rPart.substr(0, ap));
                    constexpr std::string_view kNegPfx = "0 - static_cast<std::uint32_t>(";
                    if (negPart.starts_with(kNegPfx) && negPart.back() == ')') {
                        auto cmpPart = stripOuterParens(negPart.substr(kNegPfx.size(), negPart.size() - kNegPfx.size() - 1));
                        if (cmpPart.ends_with(" != 0")) {
                            auto xSv = unwrapSafeNzArg(cmpPart.substr(0, cmpPart.size() - 5));
                            if (isValidSlpLeafArg(xSv)) {
                                op.kind = SlpU8Op::Kind::BroadcastNzMask;
                                op.numArgs = 1;
                                op.args[0] = std::string(xSv);
                                op.immA = static_cast<std::uint8_t>(*xorOpt & 0xFFULL);
                                op.immB = static_cast<std::uint8_t>(*andOpt & 0xFFULL);
                                return op;
                            }
                        }
                    }
                }
            }
        }
    }

    // 2. Check `NeZeroShl`: `(<x> != 0)` or `(static_cast<std::uint32_t>((<x> != 0)) << <sh>)`
    if (body.ends_with(" != 0")) {
        auto xSv = unwrapSafeNzArg(body.substr(0, body.size() - 5));
        if (isValidSlpLeafArg(xSv)) {
            op.kind = SlpU8Op::Kind::NeZeroShl;
            op.numArgs = 1;
            op.args[0] = std::string(xSv);
            op.immA = 0U;
            return op;
        }
    }
    if (const auto shPos = findTopLevelSep(body, " << "); shPos != std::string_view::npos) {
        if (auto shOpt = parseUintLit(stripOuterParens(body.substr(shPos + 4))); shOpt && *shOpt < 8ULL) {
            auto lPart = unwrapUintCast(body.substr(0, shPos));
            if (lPart.ends_with(" != 0")) {
                auto xSv = unwrapSafeNzArg(lPart.substr(0, lPart.size() - 5));
                if (isValidSlpLeafArg(xSv)) {
                    op.kind = SlpU8Op::Kind::NeZeroShl;
                    op.numArgs = 1;
                    op.args[0] = std::string(xSv);
                    op.immA = static_cast<std::uint8_t>(*shOpt);
                    return op;
                }
            }
        }
    }

    // 3. Check `EqConst`: `<x> == <lit>` or `static_cast<std::uint32_t>(<x>) == static_cast<std::uint32_t>(<lit>)`
    if (const auto eqPos = findTopLevelSep(body, " == "); eqPos != std::string_view::npos) {
        auto lSv = unwrapUintCast(body.substr(0, eqPos));
        auto rSv = unwrapUintCast(body.substr(eqPos + 4));
        if (auto cOpt = parseUintLit(rSv); cOpt && *cOpt <= 255ULL && isValidSlpLeafArg(lSv)) {
            op.kind = SlpU8Op::Kind::EqConst;
            op.numArgs = 1;
            op.args[0] = std::string(lSv);
            op.immA = static_cast<std::uint8_t>(*cOpt);
            return op;
        }
    }

    // 4. Check `ShrConst`: `<x> >> <sh>` (`1 <= sh <= 7`)
    if (const auto shrPos = findTopLevelSep(body, " >> "); shrPos != std::string_view::npos) {
        auto lSv = unwrapUintCast(body.substr(0, shrPos));
        auto shOpt = parseUintLit(stripOuterParens(body.substr(shrPos + 4)));
        if (shOpt && *shOpt >= 1ULL && *shOpt <= 7ULL && isValidSlpLeafArg(lSv)) {
            op.kind = SlpU8Op::Kind::ShrConst;
            op.numArgs = 1;
            op.args[0] = std::string(lSv);
            op.immA = static_cast<std::uint8_t>(*shOpt);
            return op;
        }
    }

    // 5. Check `NotMask` / `And2`: `(~<x>) & <mask>` or `<x> & <y/mask>`
    if (const auto andPos = findTopLevelSep(body, " & "); andPos != std::string_view::npos) {
        auto lSv = stripOuterParens(body.substr(0, andPos));
        auto rSv = stripOuterParens(body.substr(andPos + 3));
        if (lSv.front() == '~') {
            auto xSv = unwrapUintCast(lSv.substr(1));
            auto mOpt = parseUintLit(unwrapUintCast(rSv));
            if (isValidSlpLeafArg(xSv) && mOpt) {
                op.kind = SlpU8Op::Kind::NotMask;
                op.numArgs = 1;
                op.args[0] = std::string(xSv);
                op.immA = static_cast<std::uint8_t>(*mOpt & 0xFFULL);
                return op;
            }
        }
        auto aSv = unwrapUintCast(lSv);
        auto bSv = unwrapUintCast(rSv);
        if (isValidSlpLeafArg(aSv) && isValidSlpLeafArg(bSv)) {
            op.kind = SlpU8Op::Kind::And2;
            op.numArgs = 2;
            op.args[0] = std::string(aSv);
            op.args[1] = std::string(bSv);
            op.immB = 0U; // 2nd arg is ident
            return op;
        }
        if (auto mOpt = parseUintLit(bSv); mOpt && isValidSlpLeafArg(aSv)) {
            op.kind = SlpU8Op::Kind::And2;
            op.numArgs = 1;
            op.args[0] = std::string(aSv);
            op.immA = static_cast<std::uint8_t>(*mOpt & 0xFFULL);
            op.immB = 1U; // 2nd arg is const immA
            return op;
        }
    }

    // 6. Check `Xor2`: `<x> ^ <y>`
    if (const auto xorPos = findTopLevelSep(body, " ^ "); xorPos != std::string_view::npos) {
        auto aSv = unwrapUintCast(body.substr(0, xorPos));
        auto bSv = unwrapUintCast(body.substr(xorPos + 3));
        if (isValidSlpLeafArg(aSv) && isValidSlpLeafArg(bSv)) {
            op.kind = SlpU8Op::Kind::Xor2;
            op.numArgs = 2;
            op.args[0] = std::string(aSv);
            op.args[1] = std::string(bSv);
            return op;
        }
    }

    // 7. Check `OrShlList` (1..8 terms separated by ` | `, each `<leaf>`, `(<leaf> & <mask>)`, or `((<leaf> [& <mask>]) << <0..7>)`)!
    const auto parts = splitTopLevelSepList(body, " | ");
    if (parts.size() >= 1U && parts.size() <= 8U) {
        op.kind = SlpU8Op::Kind::OrShlList;
        op.numArgs = static_cast<std::uint8_t>(parts.size());
        bool allOk = true;
        for (std::size_t k = 0; k < parts.size(); ++k) {
            auto p = stripOuterParens(parts[k]);
            std::uint8_t sh = 0U;
            std::uint8_t mk = 0xFFU;
            if (const auto sp = findTopLevelSep(p, " << "); sp != std::string_view::npos) {
                auto shOpt = parseUintLit(stripOuterParens(p.substr(sp + 4)));
                if (!shOpt || *shOpt >= 8ULL) { allOk = false; break; }
                sh = static_cast<std::uint8_t>(*shOpt);
                p = p.substr(0, sp);
            }
            p = unwrapUintCast(p);
            if (const auto ap = findTopLevelSep(p, " & "); ap != std::string_view::npos) {
                auto mOpt = parseUintLit(unwrapUintCast(p.substr(ap + 3)));
                if (!mOpt) { allOk = false; break; }
                mk = static_cast<std::uint8_t>(*mOpt & 0xFFULL);
                p = unwrapUintCast(p.substr(0, ap));
            }
            if (!isValidSlpLeafArg(p)) { allOk = false; break; }
            op.args[k] = std::string(p);
            op.shifts[k] = sh;
            op.masks[k] = mk;
        }
        if (allOk) return op;
    }

    return std::nullopt;
}

inline bool runRecordBitPlaneSlpPass(std::vector<emit::ModelStatement>& stmts,
                                     ArrayLoopOptStats& stats,
                                     std::size_t& uid,
                                     bool allowDeclSweep = true,
                                     const std::unordered_set<std::string>* liveOutsideVars = nullptr) {
    if (!core::generationFlag("progsynth-p15-slp", true)) return false;
    if (stmts.size() < 64) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentsP13(stmts);
    P13WriteIndex writeIdx;
    writeIdx.build(stmts);

    std::unordered_map<std::string, std::size_t> defCount;
    std::unordered_set<std::string> u8Decls;
    std::unordered_set<std::string> u16Decls;
    std::vector<std::optional<SlpU8Op>> parsedOps(stmts.size());

    for (std::size_t i = 0; i < stmts.size(); ++i) {
        for (const auto ln : splitLinesTrimmed(stmts[i].code)) {
            if (ln.starts_with("std::uint8_t ") && ln.ends_with("{};")) {
                const auto v = trimSv(ln.substr(13, ln.size() - 16));
                if (isValidIdentSv(v)) u8Decls.insert(std::string(v));
            } else if (ln.starts_with("std::uint16_t ") && ln.ends_with("{};")) {
                const auto v = trimSv(ln.substr(14, ln.size() - 17));
                if (isValidIdentSv(v)) u16Decls.insert(std::string(v));
            }
        }
        if (depths[i] != 0) continue;
        parsedOps[i] = parseSlpU8Stmt(stmts[i]);
        if (parsedOps[i]) {
            ++defCount[parsedOps[i]->lhsVar];
        } else {
            const auto lines = splitLinesTrimmed(stmts[i].code);
            if (lines.size() == 1) {
                std::string_view lhs, rhs;
                if (parseSimpleAssign(lines[0], lhs, rhs) && isValidIdentSv(lhs)) {
                    ++defCount[std::string(lhs)];
                } else if (lines[0].starts_with("const auto ")) {
                    const auto eq = lines[0].find(" = ");
                    if (eq != std::string_view::npos) {
                        const auto v = trimSv(lines[0].substr(11, eq - 11));
                        if (isValidIdentSv(v)) ++defCount[std::string(v)];
                    }
                }
            }
        }
    }

    enum class SlpExtMode : std::uint8_t {
        RawLow8 = 0,   // `static_cast<std::uint8_t>(expr)` — exact for low-8-bit bitwise ops (`OrShlList`, `And2`, `Xor2`, `NotMask`) and certified `uint8_t` vars
        BoolNeZero = 1 // `static_cast<std::uint8_t>((expr) != 0)` — exact for `!= 0` ops on arbitrary-width (`uint16_t` / `uint32_t` / `uint64_t` / `_BitInt`) array elements!
    };
    struct SlpExtInput {
        std::string expr;
        SlpExtMode mode = SlpExtMode::RawLow8;
    };

    auto classifySlpArgMode = [](SlpU8Op::Kind kind, bool isU8LocalVar, SlpExtMode& outMode) -> bool {
        if (isU8LocalVar) {
            outMode = SlpExtMode::RawLow8;
            return true;
        }
        // External array ref (`grh_storage_*`, `grh_state_*`, `grh_shadow_*`, `frame.*`) may have element width > 8 bits!
        switch (kind) {
        case SlpU8Op::Kind::OrShlList:
        case SlpU8Op::Kind::And2:
        case SlpU8Op::Kind::Xor2:
        case SlpU8Op::Kind::NotMask:
            outMode = SlpExtMode::RawLow8;
            return true;
        case SlpU8Op::Kind::NeZeroShl:
        case SlpU8Op::Kind::BroadcastNzMask:
            outMode = SlpExtMode::BoolNeZero;
            return true;
        case SlpU8Op::Kind::U16OrNzProducer:
        case SlpU8Op::Kind::ShrConst:
        case SlpU8Op::Kind::EqConst:
            // High bits >= 8 affect `>> sh`, `== lit`, or `uint16_t(x << s)` differently from `(x != 0)` / `uint8_t(x)` -> reject uncertified width!
            return false;
        }
        return false;
    };

    // Collect maximal straight-line runs of `parsedOps` separated by `1..3` non-op sink statements
    // (such as `Pack72` record writes or `publish` blocks)!
    struct DagBlock {
        std::size_t firstStmt = 0;
        std::size_t lastOpStmt = 0;
        std::size_t nextBlockStmt = 0; // exclusive end including sink stmts
        std::string signature;
        std::vector<SlpU8Op> ops;
        std::vector<SlpExtInput> extInputs;
        std::vector<std::size_t> outStepIdxs;
    };

    auto buildDagSignature = [&](std::size_t startIdx, std::size_t count, DagBlock& outBlk) -> bool {
        outBlk.firstStmt = startIdx;
        outBlk.lastOpStmt = startIdx + count - 1U;
        outBlk.ops.clear();
        outBlk.extInputs.clear();
        outBlk.outStepIdxs.clear();
        outBlk.ops.reserve(count);

        std::unordered_map<std::string, int> stepOfVar; // internal step index `0..K-1`
        std::unordered_map<std::string, int> extSlotOfKey; // `(arg + "#" + mode)` -> external input slot `0..M-1`
        std::unordered_map<std::string, std::size_t> internalUseCnt;
        std::unordered_set<std::string> u16Steps;
        std::unordered_set<std::string> u16ConsumedProperly;
        std::string sig;
        sig.reserve(count * 24);

        for (std::size_t k = 0; k < count; ++k) {
            const auto& opOpt = parsedOps[startIdx + k];
            if (!opOpt) return false;
            const auto& op = *opOpt;
            const bool declOk = op.isU16Lhs ? u16Decls.contains(op.lhsVar) : u8Decls.contains(op.lhsVar);
            if (defCount[op.lhsVar] != 1U || !declOk || stepOfVar.contains(op.lhsVar))
                return false;
            if (op.isU16Lhs) u16Steps.insert(op.lhsVar);

            sig += std::to_string(static_cast<int>(op.kind)) + ":" +
                   std::to_string(op.numArgs) + ":" +
                   std::to_string(op.immA) + ":" +
                   std::to_string(op.immB);
            for (std::size_t a = 0; a < op.numArgs; ++a) {
                const std::string& arg = op.args[a];
                sig += ",";
                if (const auto itS = stepOfVar.find(arg); itS != stepOfVar.end()) {
                    if (u16Steps.contains(arg)) {
                        // A `U16OrNzProducer` intermediate is ONLY bit-exact in `V8` when its sole consumer is `NeZeroShl`!
                        if (op.kind != SlpU8Op::Kind::NeZeroShl) return false;
                        u16ConsumedProperly.insert(arg);
                    }
                    sig += "s" + std::to_string(itS->second);
                    ++internalUseCnt[arg];
                } else {
                    const bool isU8Var = u8Decls.contains(arg);
                    const bool isArrInput = !isU8Var &&
                                            parseP13ArrayRef(arg, /*allowFrame=*/true, /*allow2D=*/true).has_value();
                    if (!isU8Var && !isArrInput) return false;
                    SlpExtMode mode = SlpExtMode::RawLow8;
                    if (!classifySlpArgMode(op.kind, isU8Var, mode)) return false;
                    const std::string slotKey = arg + "#" + std::to_string(static_cast<int>(mode));
                    int slot = 0;
                    if (const auto itE = extSlotOfKey.find(slotKey); itE != extSlotOfKey.end()) {
                        slot = itE->second;
                    } else {
                        if (outBlk.extInputs.size() >= 20U) return false;
                        slot = static_cast<int>(outBlk.extInputs.size());
                        extSlotOfKey[slotKey] = slot;
                        outBlk.extInputs.push_back(SlpExtInput{arg, mode});
                    }
                    sig += "i" + std::to_string(slot) + "m" + std::to_string(static_cast<int>(mode));
                }
                if (op.kind == SlpU8Op::Kind::OrShlList) {
                    sig += "<" + std::to_string(op.shifts[a]) + "&" + std::to_string(op.masks[a]);
                }
            }
            sig += ";";
            stepOfVar[op.lhsVar] = static_cast<int>(k);
            outBlk.ops.push_back(op);
        }

        // Certify every `U16OrNzProducer` had `>= 1` `NeZeroShl` consumer and ZERO external uses!
        for (std::size_t k = 0; k < count; ++k) {
            const std::string& v = outBlk.ops[k].lhsVar;
            const std::size_t expectedInternalOnly = 2U + internalUseCnt[v];
            const auto itTot = idCounts.find(v);
            const bool hasExtUse = (itTot != idCounts.end() && itTot->second > expectedInternalOnly) ||
                                   (liveOutsideVars != nullptr && liveOutsideVars->contains(v));
            if (u16Steps.contains(v)) {
                if (hasExtUse || !u16ConsumedProperly.contains(v)) return false;
                continue;
            }
            if (hasExtUse) {
                outBlk.outStepIdxs.push_back(k);
                sig += "O" + std::to_string(k) + ";";
            }
        }
        if (outBlk.outStepIdxs.empty() || outBlk.outStepIdxs.size() > 8U) return false;
        outBlk.signature = std::move(sig);
        return true;
    };

    // Scan for runs of separated `parsedOps` clusters `[s0 .. s1]` (`4 <= K <= 32`) separated by `1..3` sink statements!
    std::vector<DagBlock> blocks;
    std::size_t pos = 0;
    while (pos < stmts.size()) {
        if (!parsedOps[pos]) { ++pos; continue; }
        std::size_t endOp = pos + 1;
        while (endOp < stmts.size() && parsedOps[endOp]) ++endOp;
        const std::size_t runLen = endOp - pos;

        if (runLen >= 4U && runLen <= 32U) {
            // Find next `parsedOps` statement (skipping `1..3` depth-0 sink statements)
            std::size_t nxt = endOp;
            std::size_t nonEmptySinks = 0;
            bool sinksDepth0 = true;
            while (nxt < stmts.size() && !parsedOps[nxt] && nonEmptySinks <= 3U) {
                if (!stmts[nxt].code.empty()) {
                    if (depths[nxt] != 0) { sinksDepth0 = false; break; }
                    ++nonEmptySinks;
                }
                ++nxt;
            }
            DagBlock blk;
            if (sinksDepth0 && nonEmptySinks >= 1U && nonEmptySinks <= 3U && buildDagSignature(pos, runLen, blk)) {
                blk.nextBlockStmt = nxt;
                blocks.push_back(std::move(blk));
                pos = nxt;
                continue;
            }
        }
        pos = endOp;
    }

    if (blocks.size() < 12U) return false;

    bool anyChanged = false;
    std::unordered_set<std::string> deadVarsAll;

    std::size_t bi = 0;
    while (bi < blocks.size()) {
        std::size_t bj = bi + 1;
        while (bj < blocks.size() &&
               blocks[bj].firstStmt == blocks[bj - 1].nextBlockStmt &&
               blocks[bj].signature == blocks[bi].signature) {
            ++bj;
        }
        const std::size_t totalInst = bj - bi;
        if (totalInst < 12U) {
            bi = bj;
            continue;
        }

        // Emit chunks of 12..32 instances (`vecW = 32` for `> 16`, `16` for `12..16`)!
        std::size_t off = 0;
        while (off + 12U <= totalInst) {
            const std::size_t rem = totalInst - off;
            const std::size_t B = (rem >= 32U) ? 32U : rem;
            const bool use32 = (B > 16U);
            const std::size_t vecW = use32 ? 32U : 16U;

            const std::size_t firstBlk = bi + off;
            const std::size_t lastBlk = firstBlk + B - 1U;
            const std::size_t winFirstStmt = blocks[firstBlk].firstStmt;
            const std::size_t winLastOpStmt = blocks[lastBlk].lastOpStmt;

            // Certify ZERO writes to any external input variable/array of instances `[firstBlk .. lastBlk]`
            // inside `(winFirstStmt, winLastOpStmt)` (so hoisting all `B` DAG evaluations to `winFirstStmt` is 100% sound)!
            bool safeToHoist = true;
            for (std::size_t r = firstBlk; r <= lastBlk && safeToHoist; ++r) {
                for (const auto& extIn : blocks[r].extInputs) {
                    std::string checkKey = extIn.expr;
                    if (auto ar = parseP13ArrayRef(extIn.expr, /*allowFrame=*/true, /*allow2D=*/true)) {
                        checkKey = ar->prefix;
                    }
                    if (writeIdx.hasWriteInOpenRange(checkKey, winFirstStmt, winLastOpStmt) ||
                        stmts[winFirstStmt].code.starts_with(checkKey + " =") ||
                        stmts[winFirstStmt].code.starts_with(checkKey + "[")) {
                        safeToHoist = false;
                        break;
                    }
                }
            }
            if (!safeToHoist) break;

            const auto& proto = blocks[firstBlk];
            const std::size_t M = proto.extInputs.size();
            const std::size_t K = proto.ops.size();
            const std::size_t bid = uid++;

            // Reconstruct step-vs-extInput lookup on `proto`
            std::unordered_map<std::string, int> protoStep;
            std::unordered_map<std::string, int> protoExtKey;
            for (std::size_t m = 0; m < M; ++m) {
                const std::string key = proto.extInputs[m].expr + "#" +
                                        std::to_string(static_cast<int>(proto.extInputs[m].mode));
                protoExtKey[key] = static_cast<int>(m);
            }
            for (std::size_t k = 0; k < K; ++k) protoStep[proto.ops[k].lhsVar] = static_cast<int>(k);

            auto vecArgName = [&](const std::string& protoArg, SlpU8Op::Kind opKind) -> std::string {
                if (const auto itS = protoStep.find(protoArg); itS != protoStep.end()) {
                    return "vs_" + std::to_string(itS->second);
                }
                SlpExtMode mode = SlpExtMode::RawLow8;
                (void)classifySlpArgMode(opKind, u8Decls.contains(protoArg), mode);
                const std::string key = protoArg + "#" + std::to_string(static_cast<int>(mode));
                return "vin_" + std::to_string(protoExtKey.at(key));
            };

            std::string code;
            code.reserve(1024 + (M + K) * 128);
            // Declare output arrays at enclosing scope (`grh_ps_slp_<bid>_o<p>[vecW]`)
            for (std::size_t oi = 0; oi < proto.outStepIdxs.size(); ++oi) {
                code += "alignas(" + std::to_string(vecW) + ") std::uint8_t grh_ps_slp_" +
                        std::to_string(bid) + "_o" + std::to_string(oi) + "[" + std::to_string(vecW) + "];\n";
            }
            code += "{\n";
            code += "using V8 = std::uint8_t __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            code += "using V16 = std::uint16_t __attribute__((vector_size(" + std::to_string(vecW) + ")));\n";
            code += "const V8 vz{};\n";

            for (std::size_t m = 0; m < M; ++m) {
                code += "const V8 vin_" + std::to_string(m) + " = {";
                for (std::size_t q = 0; q < vecW; ++q) {
                    if (q) code += ",";
                    if (q < B) {
                        const auto& ext = blocks[firstBlk + q].extInputs[m];
                        if (ext.mode == SlpExtMode::BoolNeZero) {
                            code += "static_cast<std::uint8_t>((" + ext.expr + ") != 0)";
                        } else {
                            code += "static_cast<std::uint8_t>(" + ext.expr + ")";
                        }
                    } else {
                        code += "0U";
                    }
                }
                code += "};\n";
            }

            auto emitShlExpr = [](const std::string& vName, unsigned sh) -> std::string {
                if (sh == 0U) return vName;
                const unsigned byteMask = (0xFFU << sh) & 0xFFU;
                return "(__builtin_bit_cast(V8, static_cast<V16>(__builtin_bit_cast(V16, " + vName + ") << " +
                       std::to_string(sh) + "U)) & static_cast<std::uint8_t>(" + std::to_string(byteMask) + "U))";
            };
            auto emitShrExpr = [](const std::string& vName, unsigned sh) -> std::string {
                const unsigned byteMask = (0xFFU >> sh) & 0xFFU;
                return "(__builtin_bit_cast(V8, static_cast<V16>(__builtin_bit_cast(V16, " + vName + ") >> " +
                       std::to_string(sh) + "U)) & static_cast<std::uint8_t>(" + std::to_string(byteMask) + "U))";
            };

            for (std::size_t k = 0; k < K; ++k) {
                const auto& op = proto.ops[k];
                const std::string lhsV = "vs_" + std::to_string(k);
                code += "const V8 " + lhsV + " = ";
                switch (op.kind) {
                case SlpU8Op::Kind::OrShlList: {
                    for (std::size_t a = 0; a < op.numArgs; ++a) {
                        if (a) code += " | ";
                        std::string term = vecArgName(op.args[a], op.kind);
                        if (op.masks[a] != 0xFFU) {
                            term = "(" + term + " & static_cast<std::uint8_t>(" + std::to_string(op.masks[a]) + "U))";
                        }
                        code += emitShlExpr(term, op.shifts[a]);
                    }
                    code += ";\n";
                    break;
                }
                case SlpU8Op::Kind::U16OrNzProducer: {
                    for (std::size_t a = 0; a < op.numArgs; ++a) {
                        if (a) code += " | ";
                        code += vecArgName(op.args[a], op.kind);
                    }
                    code += ";\n";
                    break;
                }
                case SlpU8Op::Kind::ShrConst:
                    code += emitShrExpr(vecArgName(op.args[0], op.kind), op.immA) + ";\n";
                    break;
                case SlpU8Op::Kind::And2:
                    if (op.immB != 0U) {
                        code += "(" + vecArgName(op.args[0], op.kind) + " & static_cast<std::uint8_t>(" +
                                std::to_string(op.immA) + "U));\n";
                    } else {
                        code += "(" + vecArgName(op.args[0], op.kind) + " & " + vecArgName(op.args[1], op.kind) + ");\n";
                    }
                    break;
                case SlpU8Op::Kind::Xor2:
                    code += "(" + vecArgName(op.args[0], op.kind) + " ^ " + vecArgName(op.args[1], op.kind) + ");\n";
                    break;
                case SlpU8Op::Kind::NotMask:
                    code += "((~" + vecArgName(op.args[0], op.kind) + ") & static_cast<std::uint8_t>(" +
                            std::to_string(op.immA) + "U));\n";
                    break;
                case SlpU8Op::Kind::NeZeroShl:
                    code += "(__builtin_bit_cast(V8, " + vecArgName(op.args[0], op.kind) +
                            " != vz) & static_cast<std::uint8_t>(" + std::to_string(1U << op.immA) + "U));\n";
                    break;
                case SlpU8Op::Kind::EqConst:
                    code += "(__builtin_bit_cast(V8, " + vecArgName(op.args[0], op.kind) +
                            " == (vz ^ static_cast<std::uint8_t>(" + std::to_string(op.immA) +
                            "U))) & static_cast<std::uint8_t>(1U));\n";
                    break;
                case SlpU8Op::Kind::BroadcastNzMask:
                    code += "((__builtin_bit_cast(V8, " + vecArgName(op.args[0], op.kind) +
                            " != vz) & static_cast<std::uint8_t>(" + std::to_string(op.immB) +
                            "U)) ^ static_cast<std::uint8_t>(" + std::to_string(op.immA) + "U));\n";
                    break;
                }
            }

            for (std::size_t oi = 0; oi < proto.outStepIdxs.size(); ++oi) {
                code += "__builtin_memcpy(grh_ps_slp_" + std::to_string(bid) + "_o" + std::to_string(oi) +
                        ", &vs_" + std::to_string(proto.outStepIdxs[oi]) + ", " + std::to_string(vecW) + "U);\n";
            }
            code += "}\n";

            // For each instance `q = 0..B-1`: substitute `outVar` directly inside its immediate sink statements,
            // and check if `outVar` had any uses outside `[blk.firstStmt .. blk.nextBlockStmt - 1]`; if so, also assign `outVar = arr[q];`!
            for (std::size_t q = 0; q < B; ++q) {
                const auto& blk = blocks[firstBlk + q];
                // Count internal uses inside `[blk.firstStmt .. blk.nextBlockStmt - 1]`
                for (std::size_t oi = 0; oi < blk.outStepIdxs.size(); ++oi) {
                    const std::size_t stepIdx = blk.outStepIdxs[oi];
                    const std::string& outVar = blk.ops[stepIdx].lhsVar;
                    const std::string arrElem = "grh_ps_slp_" + std::to_string(bid) + "_o" +
                                                std::to_string(oi) + "[" + std::to_string(q) + "]";
                    std::size_t sinkReplaced = 0;
                    for (std::size_t s = blk.lastOpStmt + 1; s < blk.nextBlockStmt; ++s) {
                        sinkReplaced += replaceWholeToken(stmts[s].code, outVar, arrElem);
                    }
                    // Count how many uses existed inside the DAG itself
                    std::size_t dagMentions = 0;
                    for (std::size_t k = 0; k < K; ++k) {
                        if (k == stepIdx) ++dagMentions;
                        for (std::size_t a = 0; a < blk.ops[k].numArgs; ++a) {
                            if (blk.ops[k].args[a] == outVar) ++dagMentions;
                        }
                    }
                    const std::size_t accounted = 1U /*decl*/ + dagMentions + sinkReplaced;
                    const auto itTot = idCounts.find(outVar);
                    if ((itTot != idCounts.end() && itTot->second > accounted) ||
                        (liveOutsideVars != nullptr && liveOutsideVars->contains(outVar))) {
                        code += outVar + " = " + arrElem + ";\n";
                    } else {
                        deadVarsAll.insert(outVar);
                    }
                }
                // Clear all `K` scalar op statements of `blk`!
                for (std::size_t k = 0; k < K; ++k) {
                    if (std::find(blk.outStepIdxs.begin(), blk.outStepIdxs.end(), k) == blk.outStepIdxs.end()) {
                        deadVarsAll.insert(blk.ops[k].lhsVar);
                    }
                    const std::size_t sPos = blk.firstStmt + k;
                    if (sPos != winFirstStmt) {
                        stmts[sPos].code.clear();
                        stmts[sPos].origin.reset();
                    }
                }
            }

            stmts[winFirstStmt].code = std::move(code);
            ++stats.p15RecordSlpBatches;
            stats.p15RecordSlpInstances += B;
            anyChanged = true;
            off += B;
        }
        bi = bj;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
        if (allowDeclSweep) sweepDeadLocalDecls(stmts, deadVarsAll);
    }
    return anyChanged;
}

// =============================================================================
// ENGINE 4 (P15E-4): Tiled Wide-Word Byte-Slice Masked State Copy
//   Collapses repeating `W`-byte (`W = 8, 16, 32`) wide-word guarded byte-extracts
//   `if (...) { b_k = static_cast<uint8_t>((wideArr[w] >> (8*k)) & 0xffULL); }`
//   followed by `R * W` (`R >= 1`, e.g. `24` words x `4 * 16 = 64` bytes = `1,536`
//   masked writes in `tu182.cpp` `compute_node_76955_segment_1`, 140.2 KiB `.text`!)
//   into ONE compact AVX2 all-zero-enable-skipping vector masked-update loop!
// =============================================================================

inline bool runTiledWideByteMaskedCopyPass(std::vector<emit::ModelStatement>& stmts,
                                           ArrayLoopOptStats& stats,
                                           std::size_t& uid,
                                           bool allowDeclSweep = true,
                                           const std::unordered_set<std::string>* liveOutsideVars = nullptr,
                                           const std::unordered_set<std::string>& bytePools = {}) {
    if (!core::generationFlag("progsynth-p15-slp", true)) return false;
    if (stmts.size() < 64) return false;

    bool hasHint = false;
    for (const auto& st : stmts) {
        if (st.code.find(" >> 8)) & 0xffULL));") != std::string::npos) {
            hasHint = true;
            break;
        }
    }
    if (!hasHint) return false;

    const auto depths = computeBraceDepths(stmts);
    const auto idCounts = countAllIdentsP13(stmts);
    std::unordered_set<std::string> u8Decls;
    for (const auto& st : stmts) {
        if (st.code.find("std::uint8_t ") == std::string::npos) continue;
        for (const auto ln : splitLinesTrimmed(st.code)) {
            if (ln.starts_with("std::uint8_t ") && ln.ends_with("{};")) {
                const auto v = trimSv(ln.substr(13, ln.size() - 16));
                if (isValidIdentSv(v)) u8Decls.insert(std::string(v));
            }
        }
    }

    struct MaskedByteCell {
        std::string enPrefix;
        std::size_t enIdx = 0;
        std::string dstPrefix;
        std::size_t dstIdx = 0;
        std::string valVar;
        std::string chgVar;
        bool chgIsU64 = true;
    };

    auto parseMaskedU8CellStmt = [](const emit::ModelStatement& st) -> std::optional<MaskedByteCell> {
        if (st.code.find("__builtin_unpredictable(grh_en) ? grh_val : cell") == std::string::npos)
            return std::nullopt;
        const auto lines = splitLinesTrimmed(st.code);
        if (lines.size() != 8 || lines[0] != "{" || lines[7] != "}") return std::nullopt;

        constexpr std::string_view kEnPfx = "const bool grh_en = static_cast<bool>((";
        constexpr std::string_view kEnSfx = " != 0));";
        if (!lines[1].starts_with(kEnPfx) || !lines[1].ends_with(kEnSfx)) return std::nullopt;
        auto enRef = parseP13ArrayRef(
            lines[1].substr(kEnPfx.size(), lines[1].size() - kEnPfx.size() - kEnSfx.size()),
            /*allowFrame=*/false, /*allow2D=*/true);
        if (!enRef) return std::nullopt;

        constexpr std::string_view kCellPfx = "auto& cell = ";
        if (!lines[2].starts_with(kCellPfx) || !lines[2].ends_with(";")) return std::nullopt;
        auto dstRef = parseP13ArrayRef(
            lines[2].substr(kCellPfx.size(), lines[2].size() - kCellPfx.size() - 1),
            /*allowFrame=*/false, /*allow2D=*/true);
        if (!dstRef || !dstRef->prefix.starts_with("grh_state_")) return std::nullopt;

        constexpr std::string_view kValPfx = "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((";
        constexpr std::string_view kValSfx = ") & 0xffULL)));";
        if (!lines[3].starts_with(kValPfx) || !lines[3].ends_with(kValSfx)) return std::nullopt;
        const auto valSv = trimSv(lines[3].substr(kValPfx.size(), lines[3].size() - kValPfx.size() - kValSfx.size()));
        if (valSv.empty() || !p8_detail::isPureSimpleExpr(valSv)) return std::nullopt;

        if (lines[4] != "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);")
            return std::nullopt;
        if (lines[6] != "cell = next;") return std::nullopt;

        bool isU64 = false;
        std::string chgVar;
        constexpr std::string_view kChg64 = " |= static_cast<std::uint64_t>(next != cell);";
        constexpr std::string_view kChg8  = " |= static_cast<std::uint8_t>(next != cell);";
        if (lines[5].ends_with(kChg64)) {
            isU64 = true;
            chgVar = std::string(trimSv(lines[5].substr(0, lines[5].size() - kChg64.size())));
        } else if (lines[5].ends_with(kChg8)) {
            isU64 = false;
            chgVar = std::string(trimSv(lines[5].substr(0, lines[5].size() - kChg8.size())));
        } else {
            return std::nullopt;
        }
        if (!isValidIdentSv(chgVar)) return std::nullopt;

        return MaskedByteCell{
            std::move(enRef->prefix), enRef->index,
            std::move(dstRef->prefix), dstRef->index,
            std::string(valSv), std::move(chgVar), isU64};
    };

    struct GuardedByteExtract {
        std::string lhsVar;
        std::string widePrefix;
        std::size_t wideIdx = 0;
        unsigned byteIdx = 0;
        std::string guardCond; // empty if unguarded
    };

    auto parseGuardedByteExtract = [](const emit::ModelStatement& st) -> std::optional<GuardedByteExtract> {
        if (st.code.find(" & 0xffULL));") == std::string::npos) return std::nullopt;
        const auto lines = splitLinesTrimmed(st.code);
        std::string_view assignLn;
        std::string guardStr;
        if (lines.size() == 3 && lines[0].starts_with("if (") && lines[0].ends_with(") {") && lines[2] == "}") {
            const auto cond = lines[0].substr(4, lines[0].size() - 7);
            if (!p8_detail::isPureSimpleExpr(cond)) return std::nullopt;
            guardStr = std::string(trimSv(cond));
            assignLn = lines[1];
        } else if (lines.size() == 1) {
            assignLn = lines[0];
        } else {
            return std::nullopt;
        }
        std::string_view lhs, rhs;
        if (!parseSimpleAssign(assignLn, lhs, rhs) || !isValidIdentSv(lhs) || !lhs.starts_with("grh_l_"))
            return std::nullopt;
        constexpr std::string_view kCast = "static_cast<std::uint8_t>(";
        if (!rhs.starts_with(kCast) || rhs.back() != ')') return std::nullopt;
        auto inner = stripOuterParens(rhs.substr(kCast.size(), rhs.size() - kCast.size() - 1));
        if (!inner.ends_with(" & 0xffULL")) return std::nullopt;
        auto shPart = stripOuterParens(inner.substr(0, inner.size() - 10));
        const auto shr = findTopLevelSep(shPart, " >> ");
        if (shr == std::string_view::npos) return std::nullopt;
        const auto shOpt = parseUintLit(stripOuterParens(shPart.substr(shr + 4)));
        if (!shOpt || (*shOpt % 8ULL) != 0ULL || *shOpt == 0ULL || *shOpt >= 256ULL) return std::nullopt;
        auto wideRef = parseP13ArrayRef(stripOuterParens(shPart.substr(0, shr)), /*allowFrame=*/true, /*allow2D=*/false);
        if (!wideRef) return std::nullopt;
        return GuardedByteExtract{
            std::string(lhs), std::move(wideRef->prefix), wideRef->index,
            static_cast<unsigned>(*shOpt / 8ULL), std::move(guardStr)};
    };

    struct WordTile {
        std::size_t firstStmt = 0;
        std::size_t lastStmt = 0;
        std::size_t wordBytes = 0;  // e.g. 16 for `_BitInt(128)`
        std::size_t repeats = 0;    // e.g. 4 ways => 64 bytes per word
        std::string widePrefix;
        std::size_t wideIdx = 0;
        std::string byte0Expr;
        std::string enPrefix;
        std::size_t enBase = 0;
        std::string dstPrefix;
        std::size_t dstBase = 0;
        std::string chgVar;
        bool chgIsU64 = true;
        std::vector<std::string> deadByteVars;
    };

    // Match a single `WordTile` starting at `startIdx`:
    //   lane 0: `MaskedByteCell` with `byte0Expr`
    //   lanes `b = 1 .. W-1`: `GuardedByteExtract(wide[w], b)` + `MaskedByteCell` using `b_var`
    //   repeated lanes `b = W .. R*W - 1`: `MaskedByteCell` cycling `[byte0Expr, b_1, ..., b_{W-1}]`!
    auto tryParseWordTile = [&](std::size_t startIdx) -> std::optional<WordTile> {
        if (startIdx >= stmts.size() || depths[startIdx] != 0) return std::nullopt;
        auto c0 = parseMaskedU8CellStmt(stmts[startIdx]);
        if (!c0) return std::nullopt;

        WordTile wt;
        wt.firstStmt = startIdx;
        wt.byte0Expr = c0->valVar;
        wt.enPrefix = c0->enPrefix;
        wt.enBase = c0->enIdx;
        wt.dstPrefix = c0->dstPrefix;
        wt.dstBase = c0->dstIdx;
        wt.chgVar = c0->chgVar;
        wt.chgIsU64 = c0->chgIsU64;

        std::vector<std::string> laneVars;
        std::vector<std::string> laneGuards;
        laneVars.push_back(wt.byte0Expr);
        laneGuards.emplace_back();

        std::size_t cur = startIdx + 1;
        // Parse `b = 1 .. W-1` pairs `(extract, cell)`
        while (cur + 1 < stmts.size() && depths[cur] == 0 && depths[cur + 1] == 0) {
            auto ext = parseGuardedByteExtract(stmts[cur]);
            if (!ext || ext->byteIdx != laneVars.size()) break;
            if (laneVars.size() == 1U) {
                wt.widePrefix = ext->widePrefix;
                wt.wideIdx = ext->wideIdx;
            } else if (ext->widePrefix != wt.widePrefix || ext->wideIdx != wt.wideIdx) {
                return std::nullopt;
            }
            auto cb = parseMaskedU8CellStmt(stmts[cur + 1]);
            if (!cb || cb->valVar != ext->lhsVar ||
                cb->enPrefix != wt.enPrefix || cb->enIdx != wt.enBase + laneVars.size() ||
                cb->dstPrefix != wt.dstPrefix || cb->dstIdx != wt.dstBase + laneVars.size() ||
                cb->chgVar != wt.chgVar || cb->chgIsU64 != wt.chgIsU64) {
                return std::nullopt;
            }
            laneVars.push_back(ext->lhsVar);
            laneGuards.push_back(std::move(ext->guardCond));
            wt.deadByteVars.push_back(ext->lhsVar);
            cur += 2;
        }

        const std::size_t W = laneVars.size();
        if (W != 8U && W != 16U && W != 32U) return std::nullopt;
        wt.wordBytes = W;

        // Parse remaining `r = 1 .. R-1` tile repetitions of `W` `MaskedByteCell`s!
        std::size_t totalCells = W;
        while (cur < stmts.size() && depths[cur] == 0) {
            auto cb = parseMaskedU8CellStmt(stmts[cur]);
            if (!cb || cb->enPrefix != wt.enPrefix || cb->enIdx != wt.enBase + totalCells ||
                cb->dstPrefix != wt.dstPrefix || cb->dstIdx != wt.dstBase + totalCells ||
                cb->valVar != laneVars[totalCells % W] ||
                cb->chgVar != wt.chgVar || cb->chgIsU64 != wt.chgIsU64) {
                break;
            }
            ++totalCells;
            ++cur;
        }
        if ((totalCells % W) != 0U) return std::nullopt;
        wt.repeats = totalCells / W;
        wt.lastStmt = cur - 1U;

        // Soundness invariant: For every guarded byte extract `b = 1 .. W-1`, if `laneGuards[b]` is non-empty,
        // verify it is a pure top-level `||`-disjunction covering `(enPrefix[enBase + r * W + b] != 0)` for ALL `r`!
        auto guardDisjunctionCovers = [](std::string_view guard, std::string_view reqTerm) -> bool {
            std::string_view rest = stripOuterParens(guard);
            if (findTopLevelSep(rest, " && ") != std::string_view::npos) return false;
            while (!rest.empty()) {
                const auto pos = findTopLevelSep(rest, " || ");
                const std::string_view part = stripOuterParens(pos == std::string_view::npos ? rest : rest.substr(0, pos));
                if (part == reqTerm) return true;
                if (pos == std::string_view::npos) break;
                rest = rest.substr(pos + 4);
            }
            return false;
        };
        for (std::size_t b = 1; b < W; ++b) {
            if (laneGuards[b].empty()) continue;
            for (std::size_t r = 0; r < wt.repeats; ++r) {
                const std::string reqTerm =
                    wt.enPrefix + "[" + std::to_string(wt.enBase + r * W + b) + "] != 0";
                if (!guardDisjunctionCovers(laneGuards[b], reqTerm)) {
                    return std::nullopt;
                }
            }
        }

        // Certify `deadByteVars` have ZERO uses outside `[wt.firstStmt .. wt.lastStmt]` (except top-level decl)!
        for (const auto& bv : wt.deadByteVars) {
            if (liveOutsideVars != nullptr && liveOutsideVars->contains(bv)) return std::nullopt;
            const std::size_t declCnt = u8Decls.contains(bv) ? 1U : 0U;
            const auto it = idCounts.find(bv);
            if (it == idCounts.end() || it->second != (1U + declCnt + wt.repeats)) return std::nullopt;
        }
        // Require certified byte storage for both enable and destination arrays!
        if (!isBytePoolPrefix(wt.enPrefix, bytePools) || !isBytePoolPrefix(wt.dstPrefix, bytePools))
            return std::nullopt;
        // Disjointness: `dstPrefix` must differ from `enPrefix`, `widePrefix`, AND must NOT appear in `byte0Expr`
        // (nor may `byte0Expr` reference any mutable array base that could alias `dstPrefix` or `chgVar`)!
        if (wt.dstPrefix == wt.enPrefix || wt.dstPrefix == wt.widePrefix) return std::nullopt;
        const std::string dstBase = wt.dstPrefix.substr(0, wt.dstPrefix.find('['));
        if (wt.byte0Expr.find(dstBase) != std::string::npos ||
            wt.byte0Expr.find(wt.chgVar) != std::string::npos)
            return std::nullopt;
        return wt;
    };

    bool anyChanged = false;
    std::unordered_set<std::string> deadVarsAll;

    std::size_t i = 0;
    while (i < stmts.size()) {
        auto t0 = tryParseWordTile(i);
        if (!t0) { ++i; continue; }

        std::vector<WordTile> run;
        run.push_back(std::move(*t0));
        std::size_t nxtPos = run.back().lastStmt + 1;
        while (nxtPos < stmts.size()) {
            while (nxtPos < stmts.size() && stmts[nxtPos].code.empty()) ++nxtPos;
            if (nxtPos >= stmts.size()) break;
            auto tn = tryParseWordTile(nxtPos);
            if (!tn) break;
            const auto& prev = run.back();
            const std::size_t stepBytes = prev.wordBytes * prev.repeats;
            if (tn->wordBytes != prev.wordBytes || tn->repeats != prev.repeats ||
                tn->widePrefix != prev.widePrefix || tn->wideIdx != prev.wideIdx + 1U ||
                tn->enPrefix != prev.enPrefix || tn->enBase != prev.enBase + stepBytes ||
                tn->dstPrefix != prev.dstPrefix || tn->dstBase != prev.dstBase + stepBytes ||
                tn->chgVar != prev.chgVar || tn->chgIsU64 != prev.chgIsU64) {
                break;
            }
            run.push_back(std::move(*tn));
            nxtPos = run.back().lastStmt + 1;
        }

        const std::size_t numWords = run.size();
        const std::size_t tileBytes = run.front().wordBytes * run.front().repeats;
        if (numWords * tileBytes < 64U) {
            i = run.back().lastStmt + 1;
            continue;
        }

        const auto& f = run.front();
        const std::size_t W = f.wordBytes;
        const std::size_t cid = uid++;
        const std::string chgTy = f.chgIsU64 ? "std::uint64_t" : "std::uint8_t";

        std::string code;
        code.reserve(1536 + numWords * 32);
        code += "{\n";
        code += "const std::uint8_t grh_ps_tw_b0[" + std::to_string(numWords) + "] = {";
        for (std::size_t w = 0; w < numWords; ++w) {
            if (w) code += ",";
            code += "static_cast<std::uint8_t>(" + run[w].byte0Expr + ")";
        }
        code += "};\n";
        code += "if constexpr (std::endian::native == std::endian::little && sizeof(" +
                f.widePrefix + "[" + std::to_string(f.wideIdx) + "]) >= " + std::to_string(W) + "U) {\n";
        code += "for (std::size_t grh_w = 0; grh_w < " + std::to_string(numWords) + "U; ++grh_w) {\n";
        code += "const std::uint8_t* const grh_en_p = &" + f.enPrefix + "[" + std::to_string(f.enBase) +
                "U + grh_w * " + std::to_string(tileBytes) + "U];\n";

        // Fast all-zero enable skip across `tileBytes` (e.g. 64 bytes -> 2 AVX2 32B loads + `vpor` + `vpcmpeqb` + `pmovmskb`)!
        code += "#if defined(__AVX2__)\n";
        if ((tileBytes % 32U) == 0U) {
            code += "using V32 = std::uint8_t __attribute__((vector_size(32)));\n";
            code += "using S32 = char __attribute__((vector_size(32)));\n";
            code += "const V32 vz32{};\n";
            code += "V32 ve_acc{};\n";
            for (std::size_t h = 0; h < tileBytes; h += 32U) {
                code += "{ V32 ve_h; __builtin_memcpy(&ve_h, grh_en_p + " + std::to_string(h) + "U, 32U); ve_acc |= ve_h; }\n";
            }
            code += "if (__builtin_expect(__builtin_ia32_pmovmskb256(__builtin_bit_cast(S32, static_cast<V32>(ve_acc == vz32))) == -1, 1)) continue;\n";
        }
        code += "#endif\n";

        code += "std::uint8_t grh_tile[" + std::to_string(W) + "];\n";
        code += "__builtin_memcpy(grh_tile, &" + f.widePrefix + "[" + std::to_string(f.wideIdx) +
                "U + grh_w], " + std::to_string(W) + "U);\n";
        code += "grh_tile[0] = grh_ps_tw_b0[grh_w];\n";
        code += "std::uint8_t* const grh_dst_p = &" + f.dstPrefix + "[" + std::to_string(f.dstBase) +
                "U + grh_w * " + std::to_string(tileBytes) + "U];\n";

        if ((tileBytes % 32U) == 0U) {
            code += "#if defined(__AVX2__)\n";
            code += "alignas(32) std::uint8_t grh_t32[32];\n";
            for (std::size_t p = 0; p < 32U; p += W) {
                code += "__builtin_memcpy(grh_t32 + " + std::to_string(p) + "U, grh_tile, " + std::to_string(W) + "U);\n";
            }
            code += "V32 vt; __builtin_memcpy(&vt, grh_t32, 32U);\n";
            for (std::size_t h = 0; h < tileBytes; h += 32U) {
                code += "{\n";
                code += "V32 ve, vo;\n";
                code += "__builtin_memcpy(&ve, grh_en_p + " + std::to_string(h) + "U, 32U);\n";
                code += "__builtin_memcpy(&vo, grh_dst_p + " + std::to_string(h) + "U, 32U);\n";
                code += "const V32 vm = __builtin_bit_cast(V32, ve != vz32);\n";
                code += "const V32 vn = (vt & vm) | (vo & ~vm);\n";
                code += "if (__builtin_ia32_pmovmskb256(__builtin_bit_cast(S32, static_cast<V32>(vn == vo))) != -1) {\n";
                code += f.chgVar + " |= static_cast<" + chgTy + ">(1U);\n";
                code += "__builtin_memcpy(grh_dst_p + " + std::to_string(h) + "U, &vn, 32U);\n";
                code += "}\n}\n";
            }
            code += "#else\n";
            code += "for (std::size_t q = 0; q < " + std::to_string(tileBytes) + "U; ++q) {\n";
            code += "if (grh_en_p[q] != 0U) { const std::uint8_t nv = grh_tile[q & " + std::to_string(W - 1U) +
                    "U]; if (nv != grh_dst_p[q]) { " + f.chgVar + " |= static_cast<" + chgTy +
                    ">(1U); grh_dst_p[q] = nv; } }\n";
            code += "}\n";
            code += "#endif\n";
        } else {
            code += "for (std::size_t q = 0; q < " + std::to_string(tileBytes) + "U; ++q) {\n";
            code += "if (grh_en_p[q] != 0U) { const std::uint8_t nv = grh_tile[q & " + std::to_string(W - 1U) +
                    "U]; if (nv != grh_dst_p[q]) { " + f.chgVar + " |= static_cast<" + chgTy +
                    ">(1U); grh_dst_p[q] = nv; } }\n";
            code += "}\n";
        }
        code += "}\n} else {\n";
        // Big-endian fallback using exact shifts
        code += "for (std::size_t grh_w = 0; grh_w < " + std::to_string(numWords) + "U; ++grh_w) {\n";
        code += "std::uint8_t grh_tile[" + std::to_string(W) + "];\n";
        code += "grh_tile[0] = grh_ps_tw_b0[grh_w];\n";
        code += "const auto& grh_wd = " + f.widePrefix + "[" + std::to_string(f.wideIdx) + "U + grh_w];\n";
        code += "for (unsigned b = 1; b < " + std::to_string(W) + "U; ++b) grh_tile[b] = static_cast<std::uint8_t>((grh_wd >> (b * 8U)) & 0xffULL);\n";
        code += "for (std::size_t q = 0; q < " + std::to_string(tileBytes) + "U; ++q) {\n";
        code += "if (" + f.enPrefix + "[" + std::to_string(f.enBase) + "U + grh_w * " + std::to_string(tileBytes) +
                "U + q] != 0U) { auto& cell = " + f.dstPrefix + "[" + std::to_string(f.dstBase) + "U + grh_w * " +
                std::to_string(tileBytes) + "U + q]; const std::uint8_t nv = grh_tile[q & " +
                std::to_string(W - 1U) + "U]; if (nv != cell) { " + f.chgVar + " |= static_cast<" + chgTy +
                ">(1U); cell = nv; } }\n";
        code += "}\n}\n}\n}\n";
        (void)cid;

        const std::size_t firstPos = run.front().firstStmt;
        const std::size_t lastPos = run.back().lastStmt;
        auto merged = mergeStmtOrigins(stmts, firstPos, lastPos);
        stmts[firstPos] = emit::ModelStatement(std::move(code), std::move(merged));
        for (std::size_t k = firstPos + 1; k <= lastPos; ++k) {
            stmts[k].code.clear();
            stmts[k].origin.reset();
        }
        for (const auto& wt : run) {
            for (const auto& dv : wt.deadByteVars) deadVarsAll.insert(dv);
        }
        ++stats.p15TiledByteCopyRuns;
        stats.p15TiledByteCopyElems += numWords * tileBytes;
        anyChanged = true;
        i = lastPos + 1;
    }

    if (anyChanged) {
        std::erase_if(stmts, [](const emit::ModelStatement& st) { return st.code.empty(); });
        if (allowDeclSweep) sweepDeadLocalDecls(stmts, deadVarsAll);
    }
    return anyChanged;
}

// =============================================================================
// ENGINE 3A (P15E-3a): Safe Guarded Sub-Block Descent (`if (cond) { ... }`)
//   Unlocks straight-line vectorization inside guarded top-level `if (cond) { ... }`
//   sub-blocks (both multi-statement `[openIdx..closeIdx]` ranges and single
//   multi-line `if (cond) {\n ... \n}` ModelStatements) while protecting outer
//   function-scope declarations!
// =============================================================================

template <typename SubPassFn>
inline bool descendGuardedSubBlocks(std::vector<emit::ModelStatement>& stmts,
                                    ArrayLoopOptStats& stats,
                                    SubPassFn&& runOnSlice) {
    if (!core::generationFlag("progsynth-p15-slp", true)) return false;

    bool anyChanged = false;

    // Form 1: Single multi-line `ModelStatement` `"if (<pure_cond>) {\n ... \n}"` (with NO trailing `else`)!
    for (std::size_t si = 0; si < stmts.size(); ++si) {
        auto& st = stmts[si];
        if (st.code.size() < 384 || !st.code.starts_with("if (")) continue;
        const auto openNl = st.code.find(") {\n");
        if (openNl == std::string::npos || openNl > 256) continue;
        const auto condSv = std::string_view(st.code).substr(3, openNl - 2);
        if (!p8_detail::isPureSimpleExpr(condSv)) continue;
        // Verify the opening `{` at `openNl + 2` matches the VERY LAST `}` of `st.code`!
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
        if (depth != 0) continue;
        const auto tail = trimSv(std::string_view(st.code).substr(p));
        if (!tail.empty()) continue; // skip `if ... else ...`
        const std::size_t closeBrace = p - 1;
        auto innerStmts = splitTopLevelStatements(
            std::string_view(st.code).substr(openBrace + 1, closeBrace - openBrace - 1));
        if (innerStmts.size() >= 6) {
            auto liveOutside = collectLiveVarsOutsideRange(stmts, si, si);
            // Also include any `grh_*` tokens mentioned in `condSv`!
            std::size_t cp = 0;
            while (cp < condSv.size()) {
                const char c = condSv[cp];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                    const std::size_t cs = cp++;
                    while (cp < condSv.size() && isIdentChar(condSv[cp])) ++cp;
                    const auto tok = condSv.substr(cs, cp - cs);
                    if (tok.starts_with("grh_")) liveOutside.emplace(tok);
                } else {
                    ++cp;
                }
            }
            if (runOnSlice(innerStmts, liveOutside)) {
                std::string rebuilt;
                rebuilt.reserve(st.code.size());
                rebuilt.append(st.code, 0, openBrace + 1);
                rebuilt.push_back('\n');
                rebuilt += joinStatements(innerStmts);
                rebuilt += "}";
                st.code = std::move(rebuilt);
                ++stats.p15GuardedSubBlocks;
                anyChanged = true;
            }
        }
    }

    // Form 2: Multi-statement range `stmts[openIdx] == "if (<pure_cond>) {"` ... `stmts[closeIdx] == "}"` at depth 0!
    const auto depths = computeBraceDepths(stmts);
    std::size_t idx = 0;
    while (idx + 8 < stmts.size()) {
        if (depths[idx] != 0) { ++idx; continue; }
        const auto trimmed = trimSv(stmts[idx].code);
        if (!trimmed.starts_with("if (") || !trimmed.ends_with(") {") || trimmed.find('\n') != std::string_view::npos) {
            ++idx;
            continue;
        }
        const auto condSv = trimmed.substr(4, trimmed.size() - 7);
        if (!p8_detail::isPureSimpleExpr(condSv)) { ++idx; continue; }

        // Find matching closing `}` statement returning to depth 0 (with NO `else`)!
        std::size_t closeIdx = idx + 1;
        while (closeIdx < stmts.size() && depths[closeIdx] >= 1) {
            if (depths[closeIdx] == 1 && trimSv(stmts[closeIdx].code) == "}") break;
            ++closeIdx;
        }
        if (closeIdx >= stmts.size() || trimSv(stmts[closeIdx].code) != "}") {
            ++idx;
            continue;
        }
        if (closeIdx > idx + 8) {
            const auto liveOutside = collectLiveVarsOutsideRange(stmts, idx + 1, closeIdx - 1);
            std::vector<emit::ModelStatement> slice(
                std::make_move_iterator(stmts.begin() + static_cast<std::ptrdiff_t>(idx + 1)),
                std::make_move_iterator(stmts.begin() + static_cast<std::ptrdiff_t>(closeIdx)));
            const bool changed = runOnSlice(slice, liveOutside);
            // Put `slice` back into `stmts[idx + 1 .. closeIdx - 1]`!
            const std::size_t oldLen = closeIdx - idx - 1;
            if (changed) {
                stmts.erase(stmts.begin() + static_cast<std::ptrdiff_t>(idx + 1),
                            stmts.begin() + static_cast<std::ptrdiff_t>(closeIdx));
                stmts.insert(stmts.begin() + static_cast<std::ptrdiff_t>(idx + 1),
                             std::make_move_iterator(slice.begin()),
                             std::make_move_iterator(slice.end()));
                ++stats.p15GuardedSubBlocks;
                anyChanged = true;
                return true; // depths shifted; caller or outer pipeline continues cleanly
            } else {
                for (std::size_t k = 0; k < oldLen; ++k) {
                    stmts[idx + 1 + k] = std::move(slice[k]);
                }
            }
        }
        idx = closeIdx + 1;
    }

    return anyChanged;
}

// Convenience orchestrator for Wave 15B pre-P13 passes (`P15E-1`, `P15E-2a`, `P15E-2b`, `P15E-3b`, `P15E-4`)
inline bool runP15PrePasses(std::vector<emit::ModelStatement>& stmts,
                            ArrayLoopOptStats& stats,
                            std::size_t& uid,
                            bool allowDeclSweep = true,
                            const std::unordered_set<std::string>* liveOutsideVars = nullptr,
                            const std::unordered_set<std::string>& bytePools = {}) {
    bool changed = false;
    if (runTiledWideByteMaskedCopyPass(stmts, stats, uid, allowDeclSweep, liveOutsideVars, bytePools)) changed = true;
    if (runRecordBitPlaneSlpPass(stmts, stats, uid, allowDeclSweep, liveOutsideVars)) changed = true;
    if (runPlaMultiSliceDecodePass(stmts, stats, uid, allowDeclSweep, liveOutsideVars, bytePools)) changed = true;
    if (runArrayPriorityMuxProjPass(stmts, stats, uid, allowDeclSweep, liveOutsideVars)) changed = true;
    if (runScalarPriorityMuxBalancePass(stmts, stats, uid, allowDeclSweep, liveOutsideVars)) changed = true;
    return changed;
}

// Convenience orchestrator for Wave 15B post-P10/bitpack passes (`P15E-2c`)
inline bool runP15PostPasses(std::vector<emit::ModelStatement>& stmts,
                             ArrayLoopOptStats& stats,
                             std::size_t& uid,
                             bool allowDeclSweep = true) {
    bool changed = false;
    if (runPiecewiseBitPackPass(stmts, stats, uid, allowDeclSweep)) changed = true;
    return changed;
}

} // namespace wolvrix::lib::transform::progsynth::p15_detail

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_P15_WAVE_HPP
