#ifndef WOLVRIX_TRANSFORM_GRHSIM_EMIT_SKELETON_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EMIT_SKELETON_HPP

#include "core/detail/firrtl_provenance.hpp"
#include "transform/grhsim-emit/shape.hpp"

namespace wolvrix::lib::transform::emit {

enum class ComputeDispatch { Switch, Straight, GsimByte };
enum class ActivityWordDispatch { Switch, Direct, SetBits };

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
    std::string tableDefinition{};
    bool cold = false;
    bool pageAligned = false;
    std::size_t cacheGroup = 0; // 0 for shared code, otherwise one-based.
};

struct ModelTable {
    std::string name;
    std::vector<std::size_t> entries;
    bool backdoorShard = false; // One independently compiled shard of 32-bit entries.
};

struct Skeleton {
    GuardedPlan guarded;
    bool randomInit = false;
    bool packedLogic = false;
    bool logicDpi = false;
    struct TranslationUnit {
        std::size_t first;
        std::size_t count;
        std::size_t compileWeight = 0;
    };

    std::string className;
    std::string fileStem;
    std::vector<std::string> publicMembers;
    std::vector<std::string> privateMembers;
    std::size_t simThreads = 1;
    std::size_t cacheGroups = 1;
    std::size_t hierIslands = 0;
    std::size_t hierIslandLanes = 0;
    bool snapshot = false;
    std::vector<std::string> snapshotFields;
    std::vector<std::string> declarations;
    std::vector<ModelFunction> functions;
    std::vector<ModelTable> tables;
    std::vector<TranslationUnit> functionGroups;
    std::vector<TranslationUnit> tableGroups;
    PublicationStats publications;
    bool preciseRoundContinuation = false;
    int32_t maxNativeWidth = 0;
    bool dynamicCounts = false;
    bool eventTwoLayer = false;
    bool stateCut = false;
    bool hierStateCut = false;
    bool hasStateShadows = false;
    bool parallelNba = false;
    bool nbaAllRegisters = false;
    bool deferNegedge = false;
    bool activityDrivenOutputs = false;
    bool sampleState = false;
    bool waveform = false;
    std::vector<SampleObject> sampleObjects;
    std::optional<BackdoorPlan> backdoor;
    std::optional<StateTracePlan> stateTrace;
    const core::Graph* provenanceGraph = nullptr;
    std::vector<core::detail::FirrtlProvenance> nodeProvenance;
    std::vector<partition::NodeId> computeProvenanceSlots;
};

} // namespace wolvrix::lib::transform::emit

#endif
