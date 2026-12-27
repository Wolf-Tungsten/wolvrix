#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace wolvrix::lib::transform::cost {

// GrhPhysicalCost01: Shared versioned physical cost contract (Wave 5.1–5.3).
// Authoritative schema owner: Integration (`wave5_unified_cost_contract.md` §14–§15).
inline constexpr std::uint32_t kPhysicalCostSchemaVersion = 1;

enum class DistanceClass : std::uint8_t {
    SameCore = 0,
    IntraCcd = 1,
    CrossCcd = 2,
};

enum class SemanticEdgeKind : std::uint8_t {
    Data = 0,
    War = 1,
    Waw = 2,
    Effect = 3,
    StateCommit = 4,
};

enum class ExecutionMode : std::uint8_t {
    EventDriven = 0,
    GuardedGroup = 1,
    DirectFastPure = 2,
};

enum class DeliveryKind : std::uint8_t {
    Push = 0,
    PullGeneration = 1,
    DirectRead = 2,
};

enum class CostFidelity : std::uint8_t {
    ExactSample = 0,
    Derived = 1,
    Approximate = 2,
    Unknown = 3,
};

struct CostEpoch {
    std::uint64_t graphFingerprint = 0;
    std::uint32_t semanticEpoch = 0;
    std::uint32_t placementEpoch = 0;
    std::uint32_t schemaVersion = kPhysicalCostSchemaVersion;

    bool operator==(const CostEpoch&) const noexcept = default;
};

// Calibrated AMD EPYC 9654 (Zen-4, 2.40 GHz invariant TSC) physical cost priors.
// Pure local body work MUST remain identical at 8T and 64T (`localBody8 == localBody64`);
// topology differences enter strictly via explicit sync, cache-line transfer, and contention.
struct HwCostPriors {
    double tscGHz = 2.40;
    double coreToTscRatio = 0.80; // chi_T = f_TSC / f_core (~2.4 / 3.0 GHz)

    // Progress synchronization visibility handoff (zero payload lines).
    double syncIntraCcdTicks = 135.0;
    double syncCrossCcdTicks = 370.0;

    // Measured EPYC 9654 first-cache-line Double-Hop jump (N_CL: 0 -> 1 after acquire).
    double firstLineJumpIntraCcdTicks = 249.8;
    double firstLineJumpCrossCcdTicks = 784.4;

    // Zen-4 MLP plateau (1..16 distinct 64B cache lines) vs post-MLP saturation (>16 CL).
    double mlpSlopeIntraCcdTicksPerCl = 3.01;
    double mlpSlopeCrossCcdTicksPerCl = 6.07;
    double postMlpSlopeIntraCcdTicksPerCl = 8.23;
    double postMlpSlopeCrossCcdTicksPerCl = 27.87;
    std::uint32_t mlpKneeLines = 16;

    // Activity publication primitives (measured EPYC 9654).
    double localNonAtomicByteTicks = 0.8;
    double alreadySetHitTicks = 2.2;
    double uncontendedAtomicTicks = 8.0;
    double contendedAtomicSlopeCrossCcd = 28.0; // ~8t (1T) -> 218.9t (8T)
    double sameLineRemoteFirstHitTicks = 816.0;
    double sameLineRemoteIncrementalTicks = 48.0;

    // Dispatch & branch misprediction.
    double branchMispredictTicks = 12.8; // 16 core cycles * 0.80
    double dispatchStepTicks = 7.5;
    double oooProbeTicks = 4.0;

    // Objective weights (GrhPhysicalCost01 §8.3: J_8 vs J_64).
    double wMeanMakespan = 0.55;
    double wCvar95 = 0.20;
    double wWorstWorkload = 0.15;
    double wTotalWorkOverT = 0.10;

    static HwCostPriors forTopology(std::uint32_t simThreads, std::uint32_t coresPerCcd = 8) noexcept
    {
        HwCostPriors p;
        const bool singleCcd = (simThreads > 0 && simThreads <= coresPerCcd);
        if (singleCcd) {
            p.wMeanMakespan = 0.30;
            p.wCvar95 = 0.20;
            p.wWorstWorkload = 0.15;
            p.wTotalWorkOverT = 0.35;
        }
        return p;
    }

    // Piecewise cache-line episode latency L(distance, distinctLines, hasPayload).
    // Strictly zero on SameCore; separates sync-only (WAR/Effect) from Data payload transfer.
    double edgeLatencyTicks(DistanceClass dist, std::uint32_t distinctLines, bool needsSync = true) const noexcept
    {
        if (dist == DistanceClass::SameCore)
            return 0.0;
        const bool cross = (dist == DistanceClass::CrossCcd);
        double lat = needsSync ? (cross ? syncCrossCcdTicks : syncIntraCcdTicks) : 0.0;
        if (distinctLines == 0)
            return lat;
        lat += cross ? firstLineJumpCrossCcdTicks : firstLineJumpIntraCcdTicks;
        if (distinctLines > 1) {
            const std::uint32_t knee = std::max<std::uint32_t>(1, mlpKneeLines);
            const std::uint32_t inMlp = std::min<std::uint32_t>(distinctLines - 1, knee - 1);
            const std::uint32_t pastMlp = (distinctLines > knee) ? (distinctLines - knee) : 0;
            lat += static_cast<double>(inMlp) * (cross ? mlpSlopeCrossCcdTicksPerCl : mlpSlopeIntraCcdTicksPerCl);
            lat += static_cast<double>(pastMlp) * (cross ? postMlpSlopeCrossCcdTicksPerCl : postMlpSlopeIntraCcdTicksPerCl);
        }
        return lat;
    }

    // Same-line remote ownership episode cost: 1st hit = 816t, each consecutive same-line hit = +48t.
    double remoteSameLineNotifyTicks(std::uint32_t hitCount) const noexcept
    {
        if (hitCount == 0)
            return 0.0;
        return sameLineRemoteFirstHitTicks +
               static_cast<double>(hitCount - 1) * sameLineRemoteIncrementalTicks;
    }

    // Coherence pollution reacquisition probability P_reacquire = d*w / (w + d - w*d).
    static double coherenceReacquireProb(double writeRate, double readRate) noexcept
    {
        const double w = std::clamp(writeRate, 0.0, 1.0);
        const double d = std::clamp(readRate, 0.0, 1.0);
        const double denom = w + d - w * d;
        return denom > 1e-12 ? (d * w) / denom : 0.0;
    }
};

} // namespace wolvrix::lib::transform::cost
