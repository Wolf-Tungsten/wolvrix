#ifndef WOLVRIX_EMIT_GRHSIM_EXECUTION_PLAN_HPP
#define WOLVRIX_EMIT_GRHSIM_EXECUTION_PLAN_HPP

#include "core/wolvrix.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace wolvrix::lib::emit
{
    // A read-only snapshot of the actual pre-emission dispatch/activation plan.
    // IDs refer to the supplied graph and activity-schedule session. Rebuild the
    // plan after repartitioning, transforming or rescheduling that graph.
    // Counts and line estimates describe structure, never time or probabilities.
    struct GrhSimExecutionPlan
    {
        enum class Phase { Compute, Commit };
        enum class Predicate { Unknown, False, True };
        struct Group
        {
            uint32_t supernode = 0;
            std::size_t activeId = 0;
            Phase phase = Phase::Compute;
            std::size_t estimatedLines = 0;
            std::vector<core::OperationId> operations;
        };
        struct Word
        {
            std::size_t activeWord = 0;
            std::vector<uint32_t> groups;
            // Half-open ranges into groups, exactly as used by the emitter.
            std::vector<std::pair<std::size_t, std::size_t>> helperChunks;
        };
        struct Batch
        {
            std::size_t index = 0;
            Phase phase = Phase::Compute;
            std::size_t estimatedLines = 0;
            std::vector<Word> words;
        };
        struct ValueActivation
        {
            struct BitMask
            {
                uint32_t target = 0;
                std::size_t word = 0;
                uint64_t mask = 0;
            };
            core::ValueId value;
            // Active IDs, not supernode IDs. Commit groups are not in this map.
            std::vector<uint32_t> targets;
            bool inputChangeFlag = false;
            // An absent target means whole-value activation. Present entries
            // are the actual input-bit-activation planner's 64-bit masks.
            std::vector<BitMask> bitMasks;
        };
        struct StateActivation
        {
            std::string symbol;
            std::vector<uint32_t> targets;
            bool rowSelective = false;
        };
        struct Event
        {
            core::OperationId operation;
            std::vector<core::ValueId> values;
            std::vector<std::string> edges;
        };
        struct Write
        {
            core::OperationId operation;
            std::string state;
            bool shadowed = false;
            bool memory = false;
            core::ValueId enable;
            core::ValueId data;
            core::ValueId mask;
            std::vector<core::ValueId> indices;
            uint32_t dataWidth = 0;
            std::size_t rowCount = 1;
            int64_t writerOrder = 0;
            bool broadcast = false;
            // Literal proofs from the same backend constant reader used for
            // lowering. Unknown includes dynamic predicates and X/Z literals.
            Predicate enableProof = Predicate::Unknown;
            Predicate maskNonzeroProof = Predicate::Unknown;
        };
        struct CommitEventCheck
        {
            std::size_t batch = 0;
            std::size_t activeWord = 0;
            // Exact backend predicate identity, not an optimizer name match.
            std::string expression;
            uint8_t activeMask = 0;
            std::vector<uint32_t> groups;
        };
        struct CommitEnableGroup
        {
            std::string expression;
            core::ValueId representativeEnable;
            std::vector<core::OperationId> operations;
            // First guard of an all-disabled block records how many guards it covers.
            std::size_t blockSize = 0;
        };
        struct CommitWriteBody
        {
            enum class Kind { Single, Lockstep, SameReader, OrderedMemoryAffine, ScalarCompareBlock };
            Kind kind = Kind::Single;
            std::vector<core::OperationId> operations;
            // Structural source-level work, NOT instructions or time. The first
            // map is conditional on event+enable; the second additionally on a
            // change. *_upper entries include short-circuit/row-selective work.
            // A same-reader body stores all its members when ANY member changes.
            std::map<std::string, uint64_t> enabledWork;
            std::map<std::string, uint64_t> changedWork;
            // Nonempty means these maps are incomplete, never a zero-cost body.
            std::string unmodeledWork;
        };
        struct CommitWriteRun
        {
            uint32_t supernode = 0;
            std::size_t begin = 0;
            std::size_t end = 0;
            std::string eventExpression;
            bool eventHandledByDispatch = false;
            // Logical predicate groups. Ordered-memory lowering can put
            // several such tests in one loop, so this is not native branches.
            std::vector<CommitEnableGroup> enables;
            std::vector<CommitWriteBody> bodies;
        };
        struct ComputeLowering
        {
            struct Site
            {
                // Attribution within this exact schedule, not independently
                // movable weights. Fused regions retain all consumed ops;
                // the surrounding supernode remains their lowering context.
                std::vector<core::OperationId> operations;
                std::map<std::string, uint64_t> features;
            };
            uint32_t supernode = 0;
            // Special lowering membership and ordinary operations are disjoint.
            // Ordinary operations remain an explicit unpriced fallback: their
            // result-width descriptors are NOT a lowered instruction estimate.
            std::vector<core::OperationId> loweredOperations;
            std::vector<core::OperationId> genericOperations;
            std::map<std::string, uint64_t> features;
            std::string unmodeledWork;
            std::vector<Site> sites;
        };

        core::GraphId graph;
        std::string graphName;
        std::size_t activeFlagBits = 0;
        std::vector<Group> groups;
        std::vector<Batch> batches;
        std::vector<ValueActivation> inputs;
        std::vector<ValueActivation> boundaries;
        std::vector<StateActivation> states;
        std::vector<Event> events;
        std::vector<Write> writes;
        // For each entry, apply the active writes to one state in this order
        // after the regular commit batches. Operands still hold compute results.
        std::vector<std::vector<core::OperationId>> orderedWritesByState;
        std::vector<CommitEventCheck> commitEventChecks;
        std::vector<CommitWriteRun> commitWriteRuns;
        std::vector<ComputeLowering> computeLowering;
        // Explicit coverage boundary for the read-only late guard snapshot.
        std::vector<core::OperationId> unmodeledCommitWrites;
        bool eventQualifiedContinuation = false;
        std::map<std::string, uint64_t> storageFeatures;
        // These variants can bypass ordinary per-group dispatch. The snapshot
        // records them explicitly; a consumer must not assume default dispatch.
        bool inputFullpass = false;
        bool posedgeFullpass = false;
        bool fullActiveWordConsume = false;
        bool pureEventWordBypass = false;
        bool inputBitActivation = false;
        bool producerDirtyWords = false;
        bool sharedDeferredActivation = false;
        bool activationOverlays = false;
    };
}

#endif
