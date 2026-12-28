#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_LOCAL_SYNTH_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_LOCAL_SYNTH_HPP

#include "transform/grhsim-partition/local.hpp"

#include <span>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::progsynth {

// P2.1b: Lower single-use `sim::op::popcount(sim::op::bitpack(b0..bN))` to
// balanced pairwise addition (`LocalDiscretePopSum`) and `< 8`-arm
// `sim::op::ctz(sim::op::bitpack(b0..bN), fallback)` to branchless ternary
// (`LocalSmallPriority`), omitting the dead `bitpack` op.
void planLocalDiscreteIdioms(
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

// P2.1c: Collapse Chisel OHToUInt(x) binary-fold trees (8/16/32/64-bit -> 3/4/5/6-bit,
// 21 serial ops per instance; 238 instances inside #1 heaviest 64T CP task compute_node_23962!)
// into 100% bit-exact `grh_progsynth_ohtouint_u{32,64}` (works inside segmented nodes too!).
void planLocalOhToUInt(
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

// P2.4: Collapse >= 16 byte-lane `(sliceStatic(wideBitInt, 8*k, 8) != 0)` checks
// from the same >64-bit `_BitInt` into a single AVX-512 `_mm512_test_epi8_mask`
// call (`LocalWideByteNonZero`), omitting single-use byte slices via reverse-topo DCE.
void planLocalWideByteNonZero(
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

// P2.2: Multi-Output Row-Wise AVX-512 `vpternlogd 0xF8` Matrix SIMD (`tu664` class)
// AND Reusable Contiguous-With-Permutation `vpshufb` Kernels (`tu907` class),
// with exact `canonUserMembers` + `pinnedByLocal` + strict reverse-topo DCE.
void planLocalMatrixSimd(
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

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_LOCAL_SYNTH_HPP
