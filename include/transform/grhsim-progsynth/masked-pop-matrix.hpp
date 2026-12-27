#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_MASKED_POP_MATRIX_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_MASKED_POP_MATRIX_HPP

#include "transform/grhsim-partition/local.hpp"

#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::progsynth {

// P3E.1: Direct Byte-Lane AVX-512 Masked Popcount Matrix (`8T 54653/54652`, `64T 117936/117940`).
// Runs in `local.cpp` strictly BEFORE `planLocalDiscreteIdioms()` so it sees raw
// `sim::op::popcount(sim::op::bitpack(bitAnd(sel_r, data_{r,c})...))` patterns
// before discrete pop-sum lowering.
// Supports both:
//   - Stride-1 (M in [8, 64] outputs sharing K in [8, 255] selectors), and
//   - Interleave-2 (2*H outputs with 2 selector vectors sharing K * H data columns).
void planLocalMaskedPopMatrix(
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

// Emit self-contained C++ block computing `alignas(64) std::uint8_t grh_ps_popm_<id>[M]`.
// Automatically detects stride-1 (`pool[base + c]`) and interleave-2 contiguity in
// `dataExprs` to emit the direct 4-accumulator AVX-512 byte-lane kernel (zero pointer
// arrays, zero `.rodata`, PROT_NONE-safe masked tails) with exact portable fallback.
std::string emitMaskedPopMatrix(
    std::uint32_t id,
    const partition::LocalMaskedPopMatrix& pm,
    std::span<const std::string> sel0Exprs,
    std::span<const std::string> sel1Exprs,
    std::span<const std::string> dataExprs);

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_MASKED_POP_MATRIX_HPP
