#include "core/generation_options.hpp"
#include "transform/grhsim-progsynth/decode-dictionary.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"

#include "../grhsim-simplify/local-rules.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace wolvrix::lib::transform::progsynth {
namespace {

using namespace core;
namespace op = dialect::grh::op;

bool isUnsignedTwoStateScalar(const Graph& graph, ValueId v) {
    if (!v) return false;
    const auto t = graph.valueLogicalType(v);
    return t.kind == ValueType::Logic && t.domain == LogicDomain::TwoState &&
           t.shape.empty() && !t.isSigned;
}

std::uint32_t widthMask32(int w) {
    return w >= 32 ? ~std::uint32_t{0} : ((std::uint32_t{1} << w) - 1U);
}

std::uint32_t portablePext32(std::uint32_t x, std::uint32_t mask) noexcept {
    std::uint32_t out = 0;
    std::uint32_t bit = 1;
    while (mask) {
        const std::uint32_t lsb = mask & (0U - mask);
        if (x & lsb) out |= bit;
        bit <<= 1;
        mask &= mask - 1U;
    }
    return out;
}

std::uint32_t portablePdep32(std::uint32_t packed, std::uint32_t mask) noexcept {
    std::uint32_t out = 0;
    std::uint32_t bit = 1;
    while (mask) {
        const std::uint32_t lsb = mask & (0U - mask);
        if (packed & bit) out |= lsb;
        bit <<= 1;
        mask &= mask - 1U;
    }
    return out;
}

struct FamilySpec {
    std::size_t familyId = 0;
    std::uint32_t mask = 0;
    std::vector<std::uint32_t> constants; // 1-based ordinal is (idx + 1)
};

struct CanonicalFamily {
    std::uint32_t mask = 0;
    std::vector<std::uint32_t> constants;
    bool operator<(const CanonicalFamily& o) const {
        if (mask != o.mask) return mask < o.mask;
        return constants < o.constants;
    }
    bool operator==(const CanonicalFamily&) const = default;
};

struct NodeGroup {
    partition::NodeId node = partition::noNode;
    ValueId baseInput;
    std::vector<FamilySpec> families;
    std::uint32_t supportMask = 0;
    std::size_t totalRows = 0;
};

struct BitsetKey {
    std::vector<std::uint64_t> words;
    bool operator<(const BitsetKey& o) const { return words < o.words; }
    bool operator==(const BitsetKey&) const = default;
};

std::uint8_t lookupDict(const DecodeDictionaryPlan::Dict& d, std::uint32_t x, std::uint32_t fam) noexcept {
    const std::uint32_t lo = portablePext32(x, d.loMask);
    const std::uint32_t hi = portablePext32(x, d.hiMask);
    const std::uint32_t lc = d.loClass[lo];
    const std::uint32_t hc = d.hiClass[hi];
    const std::uint32_t sig = d.sigId[lc * d.numHiClasses + hc];
    if (d.nibblePacked) {
        const std::uint8_t byte = d.ordinals[sig * d.rowBytes + (fam >> 1)];
        return static_cast<std::uint8_t>((fam & 1U) ? (byte >> 4) : (byte & 0xFU));
    }
    return d.ordinals[sig * d.rowBytes + fam];
}

// Build and EXHAUSTIVELY verify a 2-stage PEXT dictionary for `canonical`.
std::optional<DecodeDictionaryPlan::Dict> synthesizeAndVerifyDict(
    std::size_t dictId,
    const std::vector<CanonicalFamily>& canonical,
    std::uint32_t supportMask,
    std::size_t maxDictBytes)
{
    const unsigned supportBits = static_cast<unsigned>(std::popcount(supportMask));
    if (supportBits == 0 || supportBits > 22 || canonical.empty()) return std::nullopt;
    const std::uint32_t F = static_cast<std::uint32_t>(canonical.size());

    // Verify max row count <= 255 (fits in uint8_t; nibble-packed if <= 15).
    std::size_t maxOrd = 0;
    std::size_t totalRows = 0;
    for (const auto& cf : canonical) {
        if (cf.constants.size() > 255) return std::nullopt;
        maxOrd = std::max(maxOrd, cf.constants.size());
        totalRows += cf.constants.size();
    }
    const bool nibblePacked = (maxOrd <= 15);
    const std::uint32_t rowBytes = nibblePacked ? ((F + 1U) / 2U) : F;

    // Split supportMask bits into loMask (lowest floor(B/2) bits) and hiMask (remaining bits).
    const unsigned loBits = supportBits / 2U;
    const unsigned hiBits = supportBits - loBits;
    std::uint32_t loMask = 0;
    std::uint32_t hiMask = 0;
    {
        unsigned seen = 0;
        for (unsigned b = 0; b < 32; ++b) {
            if ((supportMask & (1U << b)) == 0U) continue;
            if (seen < loBits) loMask |= (1U << b);
            else hiMask |= (1U << b);
            ++seen;
        }
    }
    const std::uint32_t nLo = 1U << loBits;
    const std::uint32_t nHi = 1U << hiBits;

    // Flatten all satisfiable (family, row) pairs into compact row descriptors.
    struct FlatRow {
        std::uint32_t fam = 0;
        std::uint8_t ord = 0;
        std::uint32_t loMaskPext = 0;
        std::uint32_t loConstPext = 0;
        std::uint32_t hiMaskPext = 0;
        std::uint32_t hiConstPext = 0;
    };
    std::vector<FlatRow> flat;
    flat.reserve(totalRows);
    for (std::uint32_t f = 0; f < F; ++f) {
        const std::uint32_t fm = canonical[f].mask;
        const std::uint32_t fmLo = portablePext32(fm, loMask);
        const std::uint32_t fmHi = portablePext32(fm, hiMask);
        for (std::size_t r = 0; r < canonical[f].constants.size(); ++r) {
            const std::uint32_t c = canonical[f].constants[r];
            if ((c & ~fm) != 0U) continue; // Unsatisfiable row (never matches any x & fm).
            flat.push_back({
                f,
                static_cast<std::uint8_t>(r + 1),
                fmLo,
                portablePext32(c, loMask),
                fmHi,
                portablePext32(c, hiMask),
            });
        }
    }
    const std::size_t nFlat = flat.size();
    const std::size_t nWords = (nFlat + 63U) / 64U;

    // Stage 1: Equivalence-class collapse over `lo in [0, nLo)`.
    std::vector<std::uint8_t> loClass(nLo, 0);
    std::vector<BitsetKey> loClassBits;
    {
        std::map<BitsetKey, std::uint32_t> seen;
        BitsetKey key;
        key.words.resize(nWords);
        for (std::uint32_t lo = 0; lo < nLo; ++lo) {
            std::fill(key.words.begin(), key.words.end(), 0ULL);
            for (std::size_t idx = 0; idx < nFlat; ++idx) {
                if ((lo & flat[idx].loMaskPext) == flat[idx].loConstPext)
                    key.words[idx >> 6] |= (std::uint64_t{1} << (idx & 63U));
            }
            const auto [it, inserted] = seen.try_emplace(key, static_cast<std::uint32_t>(loClassBits.size()));
            if (inserted) {
                if (loClassBits.size() >= 255) return std::nullopt;
                loClassBits.push_back(key);
            }
            loClass[lo] = static_cast<std::uint8_t>(it->second);
        }
    }

    // Stage 2: Equivalence-class collapse over `hi in [0, nHi)`.
    std::vector<std::uint8_t> hiClass(nHi, 0);
    std::vector<BitsetKey> hiClassBits;
    {
        std::map<BitsetKey, std::uint32_t> seen;
        BitsetKey key;
        key.words.resize(nWords);
        for (std::uint32_t hi = 0; hi < nHi; ++hi) {
            std::fill(key.words.begin(), key.words.end(), 0ULL);
            for (std::size_t idx = 0; idx < nFlat; ++idx) {
                if ((hi & flat[idx].hiMaskPext) == flat[idx].hiConstPext)
                    key.words[idx >> 6] |= (std::uint64_t{1} << (idx & 63U));
            }
            const auto [it, inserted] = seen.try_emplace(key, static_cast<std::uint32_t>(hiClassBits.size()));
            if (inserted) {
                if (hiClassBits.size() >= 255) return std::nullopt;
                hiClassBits.push_back(key);
            }
            hiClass[hi] = static_cast<std::uint8_t>(it->second);
        }
    }

    const std::uint32_t nLC = static_cast<std::uint32_t>(loClassBits.size());
    const std::uint32_t nHC = static_cast<std::uint32_t>(hiClassBits.size());

    // Stage 3: Build product `sigId[lc * nHC + hc]` and deduplicated `ordinals`.
    std::vector<std::uint16_t> sigId(static_cast<std::size_t>(nLC) * nHC, 0);
    std::map<std::vector<std::uint8_t>, std::uint16_t> sigMap;
    std::vector<std::uint8_t> packedOrdinals;

    std::vector<std::uint8_t> tuple(F, 0);
    for (std::uint32_t lc = 0; lc < nLC; ++lc) {
        const auto& lb = loClassBits[lc].words;
        for (std::uint32_t hc = 0; hc < nHC; ++hc) {
            const auto& hb = hiClassBits[hc].words;
            std::fill(tuple.begin(), tuple.end(), 0);
            for (std::size_t w = 0; w < nWords; ++w) {
                std::uint64_t both = lb[w] & hb[w];
                while (both) {
                    const unsigned b = static_cast<unsigned>(std::countr_zero(both));
                    both &= both - 1ULL;
                    const std::size_t idx = (w << 6) + b;
                    const auto& fr = flat[idx];
                    // Overlapping non-disjoint rows within one family are disallowed.
                    if (tuple[fr.fam] != 0) return std::nullopt;
                    tuple[fr.fam] = fr.ord;
                }
            }
            const auto [it, inserted] = sigMap.try_emplace(tuple, static_cast<std::uint16_t>(sigMap.size()));
            if (inserted) {
                if (sigMap.size() > 65535) return std::nullopt;
                const std::size_t base = packedOrdinals.size();
                packedOrdinals.resize(base + rowBytes, 0);
                if (nibblePacked) {
                    for (std::uint32_t f = 0; f < F; ++f) {
                        if ((f & 1U) == 0U) packedOrdinals[base + (f >> 1)] |= (tuple[f] & 0xFU);
                        else packedOrdinals[base + (f >> 1)] |= static_cast<std::uint8_t>((tuple[f] & 0xFU) << 4U);
                    }
                } else {
                    for (std::uint32_t f = 0; f < F; ++f) packedOrdinals[base + f] = tuple[f];
                }
            }
            sigId[static_cast<std::size_t>(lc) * nHC + hc] = it->second;
        }
    }

    const std::uint32_t nSigs = static_cast<std::uint32_t>(sigMap.size());
    const std::uint32_t totalBytes =
        static_cast<std::uint32_t>(loClass.size() + hiClass.size() +
                                   sigId.size() * sizeof(std::uint16_t) +
                                   packedOrdinals.size());
    if (totalBytes > maxDictBytes) return std::nullopt;

    DecodeDictionaryPlan::Dict dict;
    dict.id = dictId;
    dict.supportMask = supportMask;
    dict.loMask = loMask;
    dict.hiMask = hiMask;
    dict.numFamilies = F;
    dict.numLoClasses = nLC;
    dict.numHiClasses = nHC;
    dict.numSignatures = nSigs;
    dict.rowBytes = rowBytes;
    dict.nibblePacked = nibblePacked;
    dict.totalBytes = totalBytes;
    dict.loClass = std::move(loClass);
    dict.hiClass = std::move(hiClass);
    dict.sigId = std::move(sigId);
    dict.ordinals = std::move(packedOrdinals);

    // Stage 4: MANDATORY INDEPENDENT EXHAUSTIVE PROOF over ALL 2^supportBits inputs!
    // Build independent hash maps `(const -> ordinal)` per family (zero code shared with Stage 1-3).
    std::vector<std::unordered_map<std::uint32_t, std::uint8_t>> refMaps(F);
    for (std::uint32_t f = 0; f < F; ++f) {
        refMaps[f].reserve(canonical[f].constants.size() * 2 + 1);
        for (std::size_t r = 0; r < canonical[f].constants.size(); ++r) {
            refMaps[f].emplace(canonical[f].constants[r], static_cast<std::uint8_t>(r + 1));
        }
    }
    const std::uint32_t totalInputs = 1U << supportBits;
    // Fast precomputed PDEP tables for lo and hi so 2^21 proof runs in < 20 ms!
    std::vector<std::uint32_t> pdepLo(nLo), pdepHi(nHi);
    for (std::uint32_t lo = 0; lo < nLo; ++lo) pdepLo[lo] = portablePdep32(lo, loMask);
    for (std::uint32_t hi = 0; hi < nHi; ++hi) pdepHi[hi] = portablePdep32(hi, hiMask);

    // Independent verify: check all `nLo * nHi == 2^supportBits` inputs against `refMaps`!
    for (std::uint32_t hi = 0; hi < nHi; ++hi) {
        const std::uint32_t xHi = pdepHi[hi];
        const std::uint32_t hc = dict.hiClass[hi];
        for (std::uint32_t lo = 0; lo < nLo; ++lo) {
            const std::uint32_t x = xHi | pdepLo[lo];
            const std::uint32_t lc = dict.loClass[lo];
            const std::uint32_t sig = dict.sigId[lc * dict.numHiClasses + hc];
            for (std::uint32_t f = 0; f < F; ++f) {
                const std::uint32_t masked = x & canonical[f].mask;
                const auto it = refMaps[f].find(masked);
                const std::uint8_t expected = (it != refMaps[f].end()) ? it->second : 0U;
                std::uint8_t got = 0;
                if (dict.nibblePacked) {
                    const std::uint8_t b = dict.ordinals[sig * dict.rowBytes + (f >> 1)];
                    got = static_cast<std::uint8_t>((f & 1U) ? (b >> 4) : (b & 0xFU));
                } else {
                    got = dict.ordinals[sig * dict.rowBytes + f];
                }
                if (got != expected) return std::nullopt;
            }
        }
    }
    (void)totalInputs;
    (void)lookupDict;
    return dict;
}

} // namespace

DecodeDictionaryPlan buildDecodeDictionaries(
    const Graph& graph,
    const partition::Schedule& schedule)
{
    DecodeDictionaryPlan plan;
    if (!core::generationFlag("progsynth-decode-dict", true)) return plan;
    if (schedule.decodeFamilies.empty()) return plan;

    std::size_t minInstances = 3;
    if (const char* env = core::generationOption("progsynth-decode-dict-min-instances")) {
        const long v = std::strtol(env, nullptr, 10);
        if (v >= 1 && v <= 1024) minInstances = static_cast<std::size_t>(v);
    }

    constexpr std::size_t maxPerDictBytes = 16384;
    constexpr std::size_t maxTotalRodataBytes = 32768;

    // 1. Collect per-(node, baseInput) multi-family decode groups.
    std::map<std::vector<CanonicalFamily>, std::vector<NodeGroup>> clusters;

    for (partition::NodeId nodeId = 0; nodeId < schedule.nodes.size(); ++nodeId) {
        const auto& node = schedule.nodes[nodeId];
        if (node.decodeFamilies.size() < 8) continue;

        std::map<std::uint32_t, NodeGroup> byBase;
        for (const std::size_t fid : node.decodeFamilies) {
            if (fid >= schedule.decodeFamilies.size()) continue;
            const auto& fam = schedule.decodeFamilies[fid];
            if (fam.rows.empty() || !isUnsignedTwoStateScalar(graph, fam.input)) continue;
            const int inW = graph.valueWidth(fam.input);
            if (inW <= 0 || inW > 32) continue;

            ValueId baseInput = fam.input;
            std::uint32_t famMask = widthMask32(inW);
            if (const auto def = graph.valueDef(fam.input); def && graph.opKind(def) == op::bitAnd) {
                const auto args = graph.opOperands(def);
                if (args.size() == 2) {
                    const auto c0 = simplify::logicConstant(graph, args[0]);
                    const auto c1 = simplify::logicConstant(graph, args[1]);
                    if (c1 && !c1->hasUnknown() && c1->getBitWidth() <= 32 &&
                        isUnsignedTwoStateScalar(graph, args[0]) && graph.valueWidth(args[0]) <= 32) {
                        baseInput = args[0];
                        famMask = static_cast<std::uint32_t>(*c1->as<std::uint64_t>()) &
                                  widthMask32(graph.valueWidth(args[0]));
                    } else if (c0 && !c0->hasUnknown() && c0->getBitWidth() <= 32 &&
                               isUnsignedTwoStateScalar(graph, args[1]) && graph.valueWidth(args[1]) <= 32) {
                        baseInput = args[1];
                        famMask = static_cast<std::uint32_t>(*c0->as<std::uint64_t>()) &
                                  widthMask32(graph.valueWidth(args[1]));
                    }
                }
            }

            bool rowsOk = true;
            std::vector<std::uint32_t> consts;
            consts.reserve(fam.rows.size());
            for (const auto& r : fam.rows) {
                if (r.constant > 0xFFFFFFFFULL) { rowsOk = false; break; }
                consts.push_back(static_cast<std::uint32_t>(r.constant));
            }
            if (!rowsOk) continue;

            auto& ng = byBase[baseInput.index];
            ng.node = nodeId;
            ng.baseInput = baseInput;
            ng.supportMask |= famMask;
            ng.totalRows += consts.size();
            ng.families.push_back({fid, famMask, std::move(consts)});
        }

        for (auto& [_, ng] : byBase) {
            if (ng.families.size() < 8 || ng.totalRows < 96) continue;
            if (std::popcount(ng.supportMask) > 22) continue;

            // Sort families canonically so identical instances across nodes match identically.
            std::stable_sort(ng.families.begin(), ng.families.end(), [](const FamilySpec& a, const FamilySpec& b) {
                if (a.mask != b.mask) return a.mask < b.mask;
                return a.constants < b.constants;
            });

            std::vector<CanonicalFamily> key;
            key.reserve(ng.families.size());
            for (const auto& fs : ng.families) key.push_back({fs.mask, fs.constants});
            clusters[std::move(key)].push_back(std::move(ng));
        }
    }

    // 2. Synthesize & exhaustively verify one shared dictionary per qualifying cluster.
    std::size_t usedRodata = 0;
    for (const auto& [canonical, instances] : clusters) {
        if (instances.size() < minInstances) continue;
        const std::size_t budget = (usedRodata < maxTotalRodataBytes) ? (maxTotalRodataBytes - usedRodata) : 0;
        const std::size_t cap = std::min(maxPerDictBytes, budget);
        if (cap == 0) break;

        const std::size_t dictId = plan.dicts.size();
        auto dictOpt = synthesizeAndVerifyDict(dictId, canonical, instances.front().supportMask, cap);
        if (!dictOpt) continue;

        usedRodata += dictOpt->totalBytes;
        for (const auto& inst : instances) {
            for (std::uint32_t slot = 0; slot < inst.families.size(); ++slot) {
                plan.bindings.emplace(inst.families[slot].familyId,
                                      DecodeDictionaryPlan::FamilyBinding{dictId, slot, inst.baseInput});
            }
        }
        plan.dicts.push_back(std::move(*dictOpt));
    }

    if (const char* logEnv = core::generationOption("progsynth-log-stats");
        logEnv && std::string_view(logEnv) == "1") {
        std::fprintf(stderr,
                     "[grhsim-progsynth decode-dict] dicts=%zu boundFamilies=%zu totalRodataBytes=%zu\n",
                     plan.dicts.size(), plan.bindings.size(), plan.totalRodataBytes());
    }
    return plan;
}

std::string DecodeDictionaryPlan::emitDeclarations() const {
    if (dicts.empty()) return {};
    std::string out =
        "// --- grhsim-progsynth P3E.3 Shared Two-Stage PEXT Decode Dictionaries ---\n"
        "inline std::uint32_t grh_progsynth_pext_u32(std::uint32_t x, std::uint32_t mask) noexcept {\n"
        "#if defined(__BMI2__) && (defined(__clang__) || defined(__GNUC__))\n"
        "    return __builtin_ia32_pext_si(x, mask);\n"
        "#else\n"
        "    std::uint32_t r = 0, bit = 1;\n"
        "    while (mask) {\n"
        "        const std::uint32_t lsb = mask & (0U - mask);\n"
        "        if (x & lsb) r |= bit;\n"
        "        bit <<= 1;\n"
        "        mask &= mask - 1U;\n"
        "    }\n"
        "    return r;\n"
        "#endif\n"
        "}\n";
    for (const auto& d : dicts) {
        const std::string sid = std::to_string(d.id);
        out += "struct GrhProgsynthDecodeDict_" + sid + " {\n"
               "    std::uint8_t loClass[" + std::to_string(d.loClass.size()) + "];\n"
               "    std::uint8_t hiClass[" + std::to_string(d.hiClass.size()) + "];\n"
               "    std::uint16_t sigId[" + std::to_string(d.sigId.size()) + "];\n"
               "    std::uint8_t ordinals[" + std::to_string(d.ordinals.size()) + "];\n"
               "    inline std::uint8_t lookup(std::uint32_t x, std::uint32_t fam) const noexcept {\n"
               "        const std::uint32_t lo = grh_progsynth_pext_u32(x, " + std::to_string(d.loMask) + "U);\n"
               "        const std::uint32_t hi = grh_progsynth_pext_u32(x, " + std::to_string(d.hiMask) + "U);\n"
               "        const std::uint32_t sig = sigId[static_cast<std::size_t>(loClass[lo]) * " +
               std::to_string(d.numHiClasses) + "U + hiClass[hi]];\n";
        if (d.nibblePacked) {
            out += "        const std::uint8_t b = ordinals[sig * " + std::to_string(d.rowBytes) + "U + (fam >> 1U)];\n"
                   "        return static_cast<std::uint8_t>((fam & 1U) ? (b >> 4U) : (b & 0xFU));\n";
        } else {
            out += "        return ordinals[sig * " + std::to_string(d.rowBytes) + "U + fam];\n";
        }
        out += "    }\n};\n"
               "extern const GrhProgsynthDecodeDict_" + sid + " kGrhProgsynthDecodeDict_" + sid + ";\n";
    }
    return out;
}

std::string DecodeDictionaryPlan::emitDefinitions() const {
    if (dicts.empty()) return {};
    std::string out;
    auto emitU8Arr = [&](std::span<const std::uint8_t> arr) {
        out += "{";
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (i) out += ",";
            if ((i & 31U) == 0U) out += "\n";
            out += std::to_string(arr[i]);
        }
        out += "\n}";
    };
    auto emitU16Arr = [&](std::span<const std::uint16_t> arr) {
        out += "{";
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (i) out += ",";
            if ((i & 31U) == 0U) out += "\n";
            out += std::to_string(arr[i]);
        }
        out += "\n}";
    };

    for (const auto& d : dicts) {
        const std::string sid = std::to_string(d.id);
        out += "const GrhProgsynthDecodeDict_" + sid + " kGrhProgsynthDecodeDict_" + sid + " = {\n";
        emitU8Arr(d.loClass);
        out += ",\n";
        emitU8Arr(d.hiClass);
        out += ",\n";
        emitU16Arr(d.sigId);
        out += ",\n";
        emitU8Arr(d.ordinals);
        out += "\n};\n";
    }
    return out;
}

std::optional<std::string> DecodeDictionaryPlan::emitLookup(
    std::size_t familyId, std::string_view baseInputExpr) const
{
    const auto it = bindings.find(familyId);
    if (it == bindings.end()) return std::nullopt;
    const auto& b = it->second;
    return "const auto selected = static_cast<std::size_t>(kGrhProgsynthDecodeDict_" +
           std::to_string(b.dictId) + ".lookup(static_cast<std::uint32_t>(" +
           std::string(baseInputExpr) + "), " + std::to_string(b.familySlot) + "U));\n";
}

} // namespace wolvrix::lib::transform::progsynth
