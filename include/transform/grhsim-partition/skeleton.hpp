#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SKELETON_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SKELETON_HPP

#include "transform/grhsim-emit/skeleton.hpp"

namespace wolvrix::lib::transform::partition {

struct SkeletonOptions {
    std::size_t maxFunctionOps = 64;
    std::size_t maxTuFunctions = 32;
    std::size_t maxTuBytes = 512 * 1024;
    std::size_t maxEvalRounds = 256;
    std::size_t maxFixedPointRounds = 256;
    std::size_t gsimByteNodeBudget = 32 * 1024;
    std::size_t gsimByteBatchBudget = 64 * 1024;
    bool dynamicCounts = false;
    emit::ComputeDispatch dispatch = emit::ComputeDispatch::Switch;
    bool inlineLimits = emit::defaultInlineLimits;
    bool activityWordRegisters = emit::defaultActivityWordRegisters;
    emit::ActivityWordDispatch activityWordDispatch = emit::ActivityWordDispatch::Switch;
    bool elidePerfCounters = emit::defaultElidePerfCounters;
};

emit::ActivityPlan buildActivityPlan(const core::Graph& graph, const Schedule& schedule,
                                     std::size_t threads, bool preciseRoundContinuation = false,
                                     emit::ActivityPlan::StickyEnables stickyEnable = {});

emit::Skeleton planSkeleton(const core::Graph& graph, const Schedule& schedule,
                           emit::Shape&& shape, const SkeletonOptions& options, std::size_t threads);

} // namespace wolvrix::lib::transform::partition

#endif
