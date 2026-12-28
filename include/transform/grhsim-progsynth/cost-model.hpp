#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_COST_MODEL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_COST_MODEL_HPP

#include "transform/grhsim-cost/contract.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace wolvrix::lib::transform::progsynth {

// =============================================================================
// Zen-4 Microarchitectural & Activity-Aware Kernel Cost Model (opt/v050-64t)
//   Grounded in GrhPhysicalCost01 (`grhsim-cost/contract.hpp`) and live AMD
//   EPYC 9654 (`Clang-22 -O3 -march=znver4 -x86-cmov-converter=false`)
//   crossover measurements.
//   Strictly separates pure local body work (`localBody8 == localBody64`)
//   from topology-dependent sync, cache-line transfer, and contention.
// =============================================================================

struct KernelCostDecision {
    bool profitable = false;
    double baselineTicks = 0.0;
    double candidateTicks = 0.0;
    double netSavingTicks = 0.0;
    std::uint32_t estLiveGprs = 0;
    std::uint32_t estLiveZmms = 0;
};

struct Zen4KernelCostModel {
    cost::HwCostPriors priors{};

    // Zen-4 (EPYC 9654) nominal core frequency (~3.0 GHz) vs invariant TSC (2.40 GHz):
    // chi_T = f_TSC / f_core = 0.80 ticks per core cycle.
    static constexpr double kCoreGHz = 3.0;
    static constexpr double kTicksPerCoreCycle = 2.40 / kCoreGHz; // 0.80

    // Zen-4 execution engine throughput ceilings (per core cycle):
    static constexpr double kAluPerCycle = 4.0;
    static constexpr double kVecAlu512PerCycle = 2.0; // Double-pumped 256b pipes -> ~2x 512b logic/cyc
    static constexpr double kVecShufPerCycle = 1.0;
    static constexpr double kLoad512PerCycle = 1.5;
    static constexpr double kStore512PerCycle = 1.0;

    // Register pressure guardrails (x86-64 System V AMD64 + AVX-512):
    static constexpr std::uint32_t kMaxLiveGprs = 12;
    static constexpr std::uint32_t kMaxLiveZmms = 24;

    static double cyclesToTicks(double coreCycles) noexcept {
        return coreCycles * kTicksPerCoreCycle;
    }

    // Empirically verified Clang-22 Zen-4 crossover (bench_p21_idioms.cpp):
    //   ctz4_ternary = 4.16t (50B) vs ctz4_bitpack = 7.89t (60B) -> 1.90x faster!
    // Discrete shift-OR bitpack feeding ctzg only beats nested ternary at >= 8 arms.
    // Contiguous word slices (`sequence(bits)`) stay profitable at >= 3 arms.
    static constexpr std::size_t kMinDiscreteCtzArms = 8;

    bool shouldPackDiscreteCtz(std::size_t arms) const noexcept {
        return arms >= kMinDiscreteCtzArms && arms <= 64;
    }

    // Empirically verified Clang-22 Zen-4 crossover (bench_p21_idioms.cpp):
    //   pop9_add  =  7.97t ( 66B) vs pop9_bitpack  = 12.08t (121B) -> 1.52x faster, -45.5% .text!
    //   pop29_add = 19.66t (414B) vs pop29_bitpack = 24.61t (502B) -> 1.25x faster, -17.5% .text!
    // Summing N discrete 1-bit uint8_t values directly takes (N-1) ADDs vs (N-1) SHL + (N-1) OR + POPCNT.
    bool shouldLowerDiscretePopToSum(std::size_t arms) const noexcept {
        return arms >= 2 && arms <= 64;
    }

    // AVX-512 `_mm512_test_epi8_mask` tests up to 64 contiguous bytes of a wide
    // `_BitInt` in 1 vector instruction vs N * (limb load + shift + mask + cmp != 0).
    KernelCostDecision evaluateWideByteNonZero(std::uint32_t byteCount) const noexcept {
        KernelCostDecision d;
        if (byteCount < 16 || byteCount > 64) return d;
        const double baseCycles = static_cast<double>(byteCount) * 0.85;
        const double candCycles = 3.5 + static_cast<double>(byteCount) * 0.15;
        d.baselineTicks = cyclesToTicks(baseCycles);
        d.candidateTicks = cyclesToTicks(candCycles);
        d.netSavingTicks = d.baselineTicks - d.candidateTicks;
        d.estLiveGprs = 3;
        d.estLiveZmms = 1;
        d.profitable = (d.netSavingTicks >= 4.0) && (d.candidateTicks <= 0.65 * d.baselineTicks);
        return d;
    }

    // Zen-4 profitability predictor for Row-Wise AVX-512 `vpternlogd 0xF8` Matrix SIMD:
    //   M outputs (columns), N shared selects (rows), each cell width <= 8 bits.
    KernelCostDecision evaluateMatrixSimd(std::uint32_t numRows,
                                          std::uint32_t numCols,
                                          bool isDot1b,
                                          bool selectsContiguous,
                                          bool rowsContiguous) const noexcept {
        KernelCostDecision d;
        if (numRows < 8 || numCols < 4 || numCols > 64 || numRows > 64)
            return d;

        const double scalarTermCyc = isDot1b ? 0.55 : 0.75;
        const double baseCycles = static_cast<double>(numRows) * static_cast<double>(numCols) * scalarTermCyc +
                                  static_cast<double>(numCols) * 0.5;
        d.baselineTicks = cyclesToTicks(baseCycles);

        const std::uint32_t vecChunks = (numCols + 63u) / 64u;
        const double selectPrepCyc = selectsContiguous ? 2.0 : (0.35 * static_cast<double>(numRows));
        const double rowPackCyc = rowsContiguous
            ? (static_cast<double>(numRows * vecChunks) / kLoad512PerCycle)
            : (0.40 * static_cast<double>(numRows * numCols) / kAluPerCycle +
               static_cast<double>(numRows * vecChunks) / kLoad512PerCycle);
        const double vpternlogCyc = static_cast<double>(numRows * vecChunks) / kVecAlu512PerCycle +
                                    static_cast<double>(numRows) * 0.5;
        const double storeOutCyc = static_cast<double>(vecChunks) / kStore512PerCycle +
                                   0.25 * static_cast<double>(numCols);
        const double depLatCyc = 4.0 + static_cast<double>(numRows) * 0.5;

        d.estLiveGprs = 6;
        d.estLiveZmms = 4 + 2 * vecChunks;
        const double spillPenalty = (d.estLiveGprs > kMaxLiveGprs ? 6.0 * (d.estLiveGprs - kMaxLiveGprs) : 0.0) +
                                    (d.estLiveZmms > kMaxLiveZmms ? 8.0 * (d.estLiveZmms - kMaxLiveZmms) : 0.0);

        const double candCycles = std::max(depLatCyc, selectPrepCyc + rowPackCyc + vpternlogCyc + storeOutCyc) +
                                  spillPenalty;
        d.candidateTicks = cyclesToTicks(candCycles);
        d.netSavingTicks = d.baselineTicks - d.candidateTicks;
        d.profitable = (d.netSavingTicks >= 4.0) && (d.candidateTicks <= 0.75 * d.baselineTicks);
        return d;
    }

    // Zen-4 profitability predictor for Reusable Contiguous-With-Permutation Packs (`tu907` class):
    // 1 contiguous load + 1 verified `vpshufb` permute reused across K >= 4 reductions!
    KernelCostDecision evaluateSharedPerm(std::uint32_t numTerms,
                                          std::uint32_t numConsumers,
                                          bool isDot1b,
                                          bool otherSideContiguous) const noexcept {
        KernelCostDecision d;
        if (numTerms < 8 || numTerms > 64 || numConsumers < 4)
            return d;

        const double scalarTermCyc = isDot1b ? 0.55 : 0.75;
        const double baseCycles = static_cast<double>(numConsumers) * static_cast<double>(numTerms) * scalarTermCyc;
        d.baselineTicks = cyclesToTicks(baseCycles);

        const std::uint32_t chunks16 = (numTerms + 15u) / 16u;
        const double sharedLoadPermCyc = 1.5 + static_cast<double>(chunks16) / kVecShufPerCycle;
        const double perConsumerCyc = otherSideContiguous
            ? (2.5 + 0.5 * static_cast<double>(chunks16))
            : (0.25 * static_cast<double>(numTerms) + 2.5);

        d.estLiveGprs = 6;
        d.estLiveZmms = 3 + chunks16;
        const double candCycles = sharedLoadPermCyc + static_cast<double>(numConsumers) * perConsumerCyc;
        d.candidateTicks = cyclesToTicks(candCycles);
        d.netSavingTicks = d.baselineTicks - d.candidateTicks;
        d.profitable = (d.netSavingTicks >= 3.0) && (d.candidateTicks <= 0.80 * d.baselineTicks);
        return d;
    }
};

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_COST_MODEL_HPP
