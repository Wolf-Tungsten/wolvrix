#ifndef WOLVRIX_TRANSFORM_REPCUT_HPP
#define WOLVRIX_TRANSFORM_REPCUT_HPP

#include "core/transform.hpp"
#include "transform/repcut_cost_model.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wolvrix::lib::transform
{
    enum class RepcutWeightMode
    {
        kBaseline,
        kClosureAware,
    };

    struct RepcutOptions
    {
        std::string path;
        std::size_t partitionCount = 2;
        double imbalanceFactor = 0.015;
        std::string workDir = ".";
        std::string partitioner = "mt-kahypar";
        std::string mtKaHyParPreset = "deterministic-quality";
        std::size_t mtKaHyParThreads = 0;
        RepcutWeightMode weightMode = RepcutWeightMode::kBaseline;
        RepcutCostModel costModel = RepcutCostModel::kLegacy;
        uint32_t communicationWeightScale = 1;
        uint32_t communicationReceiverWeightScale = 0;
        uint32_t communicationValueEdgeWeightScale = 0;
        uint32_t maxBoundaryBundleBits = 2048;
        bool keepIntermediateFiles = false;
        bool fastReplayMaterializeOnly = false;
        std::string initialAssignment = "solver";
        double initialCoreImbalanceFactor = 0.05;
        // Materialize safe one-bit latch cones in their consumer partitions.
        bool replicateClockGateLatches = false;
        bool capturePgoOrigins = false;
    };

    // Supply one partition label per ASC of the exact input graph under
    // <path>.repcut.replay_assignment with partitioner="assignment-replay".
    struct RepcutReplayAssignment
    {
        std::vector<uint32_t> atomPartitions;
    };

    class RepcutPass : public core::Pass
    {
    public:
        RepcutPass();
        explicit RepcutPass(RepcutOptions options);

        core::PassResult run() override;

    private:
        RepcutOptions options_;
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_REPCUT_HPP
