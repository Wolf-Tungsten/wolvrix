#include "transform/grhsim/split-compute-commit.hpp"

#include "partition-internal.hpp"

namespace wolvrix::lib::transform::grhsim {

SplitComputeCommitPass::SplitComputeCommitPass(SplitComputeCommitOptions options)
    : core::Pass("split-compute-commit", "split-compute-commit", "Separate state writes from Compute"),
      options_(std::move(options))
{
}

core::PassResult SplitComputeCommitPass::run()
{
    core::PassResult result;
    core::Graph* graph = nullptr;
    try {
        graph = &detail::partitionGraph(design(), options_.top);
        if (simulationStage(*graph) != "event-output-split")
            throw std::invalid_argument("Compute/Commit split requires split-event-output");

        result.changed = true;
        for (const auto op : graph->operations())
            if (dialect::grhsim::isWriter(graph->opKind(op)))
                graph->setAttr(op, kPartition, detail::Owner{"commit"});
        graph->setMetadata("grhsim.computeCommitSplit", true);
        detail::verifyPartitionResult(*graph);
    } catch (const std::exception& exception) {
        if (graph && result.changed) markExecutionFailed(*graph, id());
        error(exception.what(), graph ? graph->symbol() : std::string{});
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform::grhsim
