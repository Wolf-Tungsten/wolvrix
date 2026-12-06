#ifndef WOLVRIX_TRANSFORM_GRHSIM_STAGE3_SKELETON_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_STAGE3_SKELETON_HPP

#include "transform/grhsim-stage3/shape.hpp"

namespace wolvrix::lib::transform::stage3 {

enum class ComputeDispatch { Switch, Straight };

struct SkeletonOptions {
    std::size_t maxFunctionOps = 64;
    std::size_t maxTuFunctions = 32;
    std::size_t maxEvalRounds = 256;
    std::size_t maxFixedPointRounds = 256;
    bool dynamicCounts = false;
    ComputeDispatch dispatch = ComputeDispatch::Switch;
    bool inlineLimits = defaultInlineLimits;
    bool activityWordRegisters = defaultActivityWordRegisters;
    bool elidePerfCounters = defaultElidePerfCounters;
};

struct ModelFunction {
    std::string result;
    std::string name;
    std::string parameters;
    std::string qualifiers;
    std::vector<std::string> statements;
    bool isPublic = false;
    std::string arguments;
};

struct ModelTable {
    std::string name;
    std::vector<std::size_t> entries;
};

struct Skeleton {
    std::string className;
    std::string fileStem;
    std::vector<std::string> publicMembers;
    std::vector<std::string> privateMembers;
    std::vector<std::string> declarations;
    std::vector<ModelFunction> functions;
    std::vector<ModelTable> tables;
    PublicationStats publications;
    bool preciseRoundContinuation = false;
    std::size_t maxTuFunctions = 32;
    std::size_t maxTuTableEntries = 2048;
    int32_t maxNativeWidth = 0;
    bool usesLargeBits = false;
    bool dynamicCounts = false;
    bool activityDrivenOutputs = false;
    ComputeDispatch dispatch = ComputeDispatch::Switch;
};

Skeleton buildSkeleton(const core::Graph& graph, const stage2::Schedule& schedule,
                       Shape&& shape, const SkeletonOptions& options, std::size_t threads);

} // namespace wolvrix::lib::transform::stage3

#endif
