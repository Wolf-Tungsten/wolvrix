#ifndef WOLVRIX_TRANSFORM_GRHSIM_GUIDE_SIZE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_GUIDE_SIZE_HPP

#include "core/wolvrix.hpp"
#include "transform/grhsim-cost/contract.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace wolvrix::lib::transform::guide {

// A zero width means the operation does not match a supported emission shape.
std::size_t emissionSizeWidth(const core::Graph& graph, core::OperationId operation);
std::optional<std::size_t> estimateEmissionSize(core::OperationKind kind, std::size_t width) noexcept;

// Wave 5.1 Zen-4 microarchitectural operation cost basis (pure local body TSC ticks,
// strictly topology-invariant: localBody8 == localBody64).
struct OpCostFeatures {
    std::uint32_t width = 0;
    std::uint16_t inputCount = 0;
    std::uint16_t limbCount = 1;
    double bodyTicks = 1.0;
    double uops = 1.0;
    double depLatencyCycles = 1.0;
    std::uint16_t loadUops = 0;
    std::uint16_t storeUops = 0;
    std::uint16_t branchCount = 0;
    cost::CostFidelity fidelity = cost::CostFidelity::Derived;
    bool variableIndex = false;
    bool wideArithmetic = false;
    bool externalEffect = false;
};

// Reconstructed word-level idiom kinds (upstream v0.5.0 R-01..R-04 + Wave 5.1 ProgSynth).
enum class Zen4IdiomKind : std::uint8_t {
    Ctz = 0,
    Clz = 1,
    Popcount = 2,
    Bitpack = 3,
    OneHotMux = 4,
    Blsi = 5,
    DecodeShift = 6,
    BroadcastMul = 7,
};

OpCostFeatures estimateZen4OpCost(const core::Graph& graph, core::OperationId operation);
OpCostFeatures estimateZen4OpCost(const core::Graph& graph, core::OperationId operation,
                                  const cost::HwCostPriors& priors);
OpCostFeatures estimateZen4IdiomCost(Zen4IdiomKind kind, std::uint32_t width,
                                     std::uint32_t elementCount = 1,
                                     const cost::HwCostPriors& priors = {}) noexcept;

} // namespace wolvrix::lib::transform::guide

#endif
