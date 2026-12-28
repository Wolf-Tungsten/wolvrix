#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_SEGMENT_TILE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_SEGMENT_TILE_HPP

#include "transform/grhsim-partition/local.hpp"

#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::progsynth {

// P3E.4: Segmented 64-Term AVX-512 Reduction Tiling (`8T 58076/58186`, `64T 110661/110662`).
// Runs in `local.cpp` strictly AFTER `planLocalMatrixSimd()` and works inside BOTH
// segmented and unsegmented nodes with ZERO frame growth (emits ONE indivisible
// C++ expression per root `bitOr`, never carrying vector accumulators across segments).
void planLocalReductionTile(
    const core::Graph& graph,
    const partition::Node& node,
    const std::unordered_set<core::ValueId, core::ValueIdHash>& boundaries,
    const std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash>& positions,
    std::span<const std::size_t> guards,
    std::span<const std::size_t> epochs,
    const std::unordered_set<core::ValueId, core::ValueIdHash>& visible,
    const std::unordered_set<core::ValueId, core::ValueIdHash>& retainedDecoderValues,
    const std::unordered_set<core::OperationId, core::OperationIdHash>& decoderRows,
    partition::LocalNode& plan,
    partition::LocalStats& stats);

// Emit a single self-contained C++ expression (type `std::uint8_t`) for a
// `LocalReductionTile`, automatically grouping maximal contiguous runs (`>= 16`
// bytes) of `(selPool[sBase + k], dataPool[dBase + k])` into `grh_progsynth_seg_tile_or_u8`
// and contiguous `oneHotMux` packed-mask arms into `grh_progsynth_seg_tile_mask64_or_u8`.
std::string emitLocalReductionTile(
    const partition::LocalReductionTile& rt,
    std::span<const std::string> selExprs,
    std::span<const std::string> dataExprs,
    std::span<const std::string> packedMaskExprs,
    std::span<const std::vector<std::string>> packedDataExprs,
    std::span<const std::string> residualExprs);

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_SEGMENT_TILE_HPP
