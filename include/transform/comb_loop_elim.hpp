#ifndef WOLVRIX_TRANSFORM_COMB_LOOP_ELIM_HPP
#define WOLVRIX_TRANSFORM_COMB_LOOP_ELIM_HPP

#include "core/transform.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace wolvrix::lib::transform
{

    struct CombLoopReport
    {
        std::string graphName;
        std::vector<wolvrix::lib::core::ValueId> loopValues;
        std::vector<wolvrix::lib::core::OperationId> loopOps;
        std::optional<wolvrix::lib::core::SrcLoc> sourceLocation;
        std::string status;
        std::string diagnosticKind;
        std::string description;
    };

    struct CombLoopElimOptions
    {
        // Maximum number of values to analyze per graph (0 means no limit).
        std::size_t maxAnalysisNodes = 0;

        // Maximum number of analysis threads (0 means use hardware concurrency).
        std::size_t numThreads = 0;

        // Whether to split values for detected false loops.
        bool fixFalseLoops = true;

        // Maximum iterations when fixing false loops.
        std::size_t maxFixIterations = 100;

        // Treat true loops as pass failures.
        bool failOnTrueLoop = false;

        // Analyze only module-local connections. Instance outputs are roots;
        // cross-module loops must be checked after hierarchy flattening.
        bool treatInstancesAsBoundary = false;

        // Enable array-aware loop analysis and fragmentation (grh.sliceArray
        // leaves the "uncertain" black hole). When false, grh.sliceArray keeps
        // the legacy behavior (analysis gives up on the loop).
        bool enableArrayFragmentation = true;

        // Maximum number of fragments produced per value while splitting a
        // loop (0 means no limit). Loops exceeding the cap are left intact
        // and reported as unresolved.
        std::size_t maxFragmentsPerValue = 4096;

        // Attempt to fix loops that contain a dynamic-index grh.sliceArray
        // (whole-interval conservative analysis + full-view re-merge). When
        // false, such loops are reported as undecidable without rewriting.
        bool fixDynamicArrayLoops = true;

        // Optional session key used to store loop reports for later inspection.
        std::string outputKey;
        // Optional JSON export of original values to their rewritten fragments.
        std::string fragmentMapPath;
        // Optional native Node add/delete/replace evidence, independent of
        // physical fragment mappings. Multi-graph paths require {graph}.
        std::string traceSemanticNodes;
        std::string traceInputSha256;
        // Optional immutable coordinator selection. A null set checks all
        // graphs; an empty set checks none. This is never serialized.
        std::shared_ptr<const std::unordered_set<std::string>> graphSelection;
    };

    class CombLoopElimPass : public core::Pass
    {
    public:
        CombLoopElimPass();
        explicit CombLoopElimPass(CombLoopElimOptions options);

        core::PassResult run() override;
        bool allowsFusedGraphPipeline() const noexcept override { return true; }
        std::unique_ptr<core::Pass> cloneGraphKernel() const override {
            if (!options_.traceSemanticNodes.empty()) return nullptr;
            return std::make_unique<CombLoopElimPass>(options_);
        }
        void finishGraphKernels(std::span<const core::PassResult> results) override;

    private:
        CombLoopElimOptions options_;
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_COMB_LOOP_ELIM_HPP
