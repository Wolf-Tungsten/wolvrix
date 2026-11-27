#ifndef WOLVRIX_TRANSFORM_DEAD_CODE_ELIM_HPP
#define WOLVRIX_TRANSFORM_DEAD_CODE_ELIM_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    struct DeadCodeElimOptions
    {
        std::string outputKey;
        std::size_t sampleLimit = 16;
        std::string traceSemanticNodes;
        std::string traceInputSha256;
        bool dropDisabledFirrtlAssertions = false;
    };

    class DeadCodeElimPass : public core::Pass
    {
    public:
        struct Stats
        {
            std::size_t graphs = 0;
            std::size_t changedGraphs = 0;
            std::size_t operationsVisited = 0;
            std::size_t opsRemoved = 0;
            std::size_t valuesRemoved = 0;
            std::size_t semanticNodesRemoved = 0;
            std::size_t semanticNameBytesRemoved = 0;
            std::size_t semanticNodesRetained = 0;
            std::size_t semanticIndirectNodesRetained = 0;
            std::size_t semanticIds = 0;
            std::size_t analysisMs = 0;
            std::size_t removalMs = 0;
            std::size_t semanticPruneMs = 0;
            std::size_t helperOpsReowned = 0;
            std::size_t helperOwnersReleased = 0;
            std::size_t helperOwnershipWork = 0;
            std::size_t helperOwnershipBudgetExhaustions = 0;
        };

        DeadCodeElimPass();
        explicit DeadCodeElimPass(DeadCodeElimOptions options);

        core::PassResult run() override;

        const Stats& stats() const noexcept { return stats_; }

    private:
        DeadCodeElimOptions options_;
        Stats stats_;
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_DEAD_CODE_ELIM_HPP
