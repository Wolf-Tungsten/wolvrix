#ifndef WOLVRIX_TRANSFORM_GRHSIM_EMIT_SKELETON_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EMIT_SKELETON_HPP

#include "core/detail/firrtl_provenance.hpp"
#include "transform/grhsim-emit/shape.hpp"

namespace wolvrix::lib::transform::emit {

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

enum class CppPurpose : std::uint8_t {
    Operation, PersistentLoad, Boundary, Activity, StateGuard, StateWrite,
    ArrayMemory, Dispatch, Call, Other
};

struct CppOrigin {
    core::OperationId operation;
    std::vector<core::OperationId> additionalOperations;
    partition::NodeId node = partition::noNode;
    bool synthetic = false;
    core::ValueId servedValue = {};
};

struct ModelStatement {
    struct Site {
        std::size_t line = 0;
        std::shared_ptr<const CppOrigin> origin;
    };

    std::string code;
    std::shared_ptr<const CppOrigin> origin;
    std::vector<Site> sites; // Line offsets of nested statements in straight dispatch.

    ModelStatement() = default;
    ModelStatement(const char* text) : code(text) {}
    ModelStatement(std::string text, std::shared_ptr<const CppOrigin> source = {})
        : code(std::move(text)), origin(std::move(source)) {}
};

struct ModelFunction {
    std::string result;
    std::string name;
    std::string parameters;
    std::string qualifiers;
    std::vector<ModelStatement> statements;
    bool isPublic = false;
    std::string arguments;
    std::shared_ptr<const CppOrigin> entryOrigin;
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
    const core::Graph* provenanceGraph = nullptr;
    std::vector<core::detail::FirrtlProvenance> nodeProvenance;
    std::vector<partition::NodeId> computeProvenanceSlots;
};

Skeleton buildSkeleton(const core::Graph& graph, const partition::Schedule& schedule,
                       Shape&& shape, const SkeletonOptions& options, std::size_t threads);

} // namespace wolvrix::lib::transform::emit

#endif
