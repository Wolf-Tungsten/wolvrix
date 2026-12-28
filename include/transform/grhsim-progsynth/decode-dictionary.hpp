#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_DECODE_DICTIONARY_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_DECODE_DICTIONARY_HPP

#include "transform/grhsim-partition/partition.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wolvrix::lib::transform::progsynth {

// P3E.3: Exact Shared Two-Stage PEXT Decode Dictionary (`8T 23750-23756`, `64T 90680-90686`).
// Clusters identical multi-family decode units sharing one 32-bit base instruction input,
// compresses all families into ONE model-wide external `.rodata` dictionary (`<= 16 KiB`
// per dictionary, `<= 32 KiB` total), exhaustively certifies 100% bit-exact equivalence
// across ALL `2^popcount(supportMask)` inputs, and preserves all original publication
// points and `grh_decode_selected_[familyId]` delta tracking.
struct DecodeDictionaryPlan {
    struct Dict {
        std::size_t id = 0;
        std::uint32_t supportMask = 0;
        std::uint32_t loMask = 0;
        std::uint32_t hiMask = 0;
        std::uint32_t numFamilies = 0;
        std::uint32_t numLoClasses = 0;
        std::uint32_t numHiClasses = 0;
        std::uint32_t numSignatures = 0;
        std::uint32_t rowBytes = 0;        // nibble-packed (ceil(F/2)) or byte-packed (F)
        bool nibblePacked = false;
        std::uint32_t totalBytes = 0;
        std::vector<std::uint8_t> loClass;   // size 2^popcount(loMask)
        std::vector<std::uint8_t> hiClass;   // size 2^popcount(hiMask)
        std::vector<std::uint16_t> sigId;    // size numLoClasses * numHiClasses
        std::vector<std::uint8_t> ordinals;  // size numSignatures * rowBytes
    };

    struct FamilyBinding {
        std::size_t dictId = 0;
        std::uint32_t familySlot = 0;
        core::ValueId baseInput;
    };

    std::vector<Dict> dicts;
    std::unordered_map<std::size_t, FamilyBinding> bindings; // schedule familyId -> binding

    bool empty() const noexcept { return dicts.empty(); }
    std::size_t totalRodataBytes() const noexcept {
        std::size_t sum = 0;
        for (const auto& d : dicts) sum += d.totalBytes;
        return sum;
    }

    // Emit `struct GrhProgsynthDecodeDict_N` + `extern const ...` declarations for `_internal.hpp`.
    std::string emitDeclarations() const;
    // Emit ONE single-copy definition block for `tables0.cpp` (or one TU `tableDefinition`).
    std::string emitDefinitions() const;
    // Emit drop-in replacement for `decoderLookup(family, layout)` (`const auto selected = ...;\n`).
    std::optional<std::string> emitLookup(std::size_t familyId, std::string_view baseInputExpr) const;
};

DecodeDictionaryPlan buildDecodeDictionaries(
    const core::Graph& graph,
    const partition::Schedule& schedule);

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_DECODE_DICTIONARY_HPP
