#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_LOCAL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_LOCAL_HPP

#include "transform/grhsim-partition/partition.hpp"

namespace wolvrix::lib::transform::partition {

struct LocalOptions {
    bool widths = true;
    bool cse = true;
    bool dead = true;
    bool selects = true;
    bool loads = true;
    bool knownBits = true;
    bool wideSlices = true;
    bool aggregates = true;
    bool effectNodes = true;
};

// Binary forms use selectTrue as the data operand. AndNot and OrNot negate
// the condition before combining it with the data operand.
enum class LocalSelect : std::uint8_t {
    None, And, Or, AndNot, OrNot, Condition, NotCondition,
    MaskTrue, MaskFalse, OnesTrue, OnesFalse
};

struct LocalProjection {
    core::ValueId value;
    std::int32_t low = 0;
    std::int32_t width = 0;

    bool operator==(const LocalProjection&) const = default;
};

struct LocalExpression {
    core::OperationKind kind;
    // Constant rewrites store an explicitly sized unsigned GRH literal.
    std::string literal;
    core::ValueId condition;
    // A mux with no projected parts selects these literals by condition.
    std::array<std::uint64_t, 2> selectConstants{};
    std::vector<LocalProjection> parts;
    core::OperationId state;
    core::OperationId rowRead;
    core::ValueId array;
    core::ValueId priorityFallback;
    std::int64_t readLow = 0;

    bool operator==(const LocalExpression&) const = default;
};

struct LocalDiscretePopSum {
    std::vector<core::ValueId> bits; // 1-bit two-state scalar terms (2..64) from omitted single-use bitpack
    std::int32_t resultWidth = 8;

    bool operator==(const LocalDiscretePopSum&) const = default;
};

struct LocalSmallPriority {
    std::vector<core::ValueId> conditions; // 1-bit two-state scalar terms (2..7) from omitted single-use bitpack
    core::ValueId fallback;
    std::int32_t resultWidth = 8;

    bool operator==(const LocalSmallPriority&) const = default;
};

struct LocalOhToUInt {
    core::ValueId source;       // unsigned two-state scalar of width 3..64
    std::int32_t sourceWidth = 32;
    std::int32_t resultWidth = 5;

    bool operator==(const LocalOhToUInt&) const = default;
};

struct LocalWideByteNonZero {
    core::ValueId source;         // >64-bit two-state scalar `_BitInt`
    std::uint32_t byteBase = 0;   // starting byte offset in source
    std::uint32_t byteCount = 0;  // number of contiguous bytes tested (16..64)

    bool operator==(const LocalWideByteNonZero&) const = default;
};

struct LocalMatrixSimd {
    bool isDot1b = false;
    bool sharedSelects = true; // true: M outputs share N selects (tu664); false: M outputs share N data bytes (tu907)
    std::int32_t resultWidth = 8;
    std::uint32_t numRows = 0; // N shared terms (8..64)
    std::uint32_t numCols = 0; // M outputs (4..64)
    std::vector<core::ValueId> sharedVals;      // size N
    std::vector<std::uint8_t> sharedInverts;    // size N (0 or 1)
    core::OperationId sharedContigState;        // non-empty iff sharedVals form a bijection on [base..base+N-1]
    std::uint64_t sharedContigBase = 0;
    std::vector<std::uint8_t> sharedPerm;       // size N: perm[i] = flatOffset - base in [0..N-1]
    std::vector<core::ValueId> matVals;         // row-major N * M
    std::vector<std::uint8_t> matInverts;       // size N * M (only non-zero when !sharedSelects)
    std::vector<std::vector<core::ValueId>> colResiduals; // size M
    std::vector<std::int32_t> colWidths;        // size M (1..8)

    bool operator==(const LocalMatrixSimd&) const = default;
};

struct LocalMaskedPopMatrix {
    std::uint32_t numTerms = 0;     // K in [8, 255]
    std::uint32_t numOutputs = 0;   // M in [8, 64]
    bool interleave2 = false;       // false: M outputs share selectors0 (8T 54653);
                                    // true:  even outputs use selectors0, odd use selectors1, sharing M/2 data cols (64T 117936)
    std::vector<core::ValueId> selectors0;     // size K (1-bit two-state scalars)
    std::vector<core::ValueId> selectors1;     // size K iff interleave2, else empty
    std::vector<core::ValueId> dataVals;       // row-major K * dataCols (dataCols = interleave2 ? M/2 : M)
    std::vector<std::int32_t> outputWidths;    // size M (1..64)

    bool operator==(const LocalMaskedPopMatrix&) const = default;
};

struct LocalReductionTile {
    struct DirectStateRef {
        core::OperationId state;
        std::vector<std::uint64_t> indices;

        bool operator==(const DirectStateRef&) const = default;
    };

    struct PackedMaskTile {
        core::ValueId selMask;                 // unsigned scalar bitmask (width 16..64)
        std::vector<core::ValueId> dataVals;   // size = width(selMask) (or arms count), each width <= 8
        std::vector<DirectStateRef> dataStateRefs; // parallel to dataVals (empty state if not direct state read)

        bool operator==(const PackedMaskTile&) const = default;
    };

    std::int32_t resultWidth = 8;              // 1..8
    std::vector<core::ValueId> sels;           // size N (0..512), 1-bit scalars
    std::vector<std::uint8_t> selInverts;      // size N (0 or 1)
    std::vector<core::ValueId> dataVals;       // size N, <=8-bit scalars
    std::vector<DirectStateRef> dataStateRefs; // parallel to dataVals (empty state if not direct state read)
    std::vector<PackedMaskTile> packedTiles;   // optional 16..64-arm oneHotMux terms folded into the same OR tree
    std::vector<core::ValueId> residuals;      // remaining unmasked OR terms (e.g. cross-segment partial OR)

    bool operator==(const LocalReductionTile&) const = default;
};

struct LocalMember {
    core::ValueId replacement;
    core::ValueId selectTrue;
    core::ValueId selectFalse;
    // Bound on the unnormalized emitted expression, or -1 if unknown.
    std::int32_t expressionWidth = -1;
    std::int32_t expression = -1;
    std::int32_t discretePopSum = -1;
    std::int32_t smallPriority = -1;
    std::int32_t ohToUInt = -1;
    std::int32_t wideByteNonZero = -1;
    std::int32_t wideByteNonZeroLane = -1;
    std::int32_t matrixSimd = -1;
    std::int32_t matrixSimdOutput = -1;
    std::int32_t maskedPopMatrix = -1;
    std::int32_t maskedPopMatrixOutput = -1;   // lane in [0..63] | (isFirst ? 0x100 : 0)
    std::int32_t reductionTile = -1;
    LocalSelect select = LocalSelect::None;
    bool omit = false;
    bool directArrayWrite = false;

    bool hasProgSynth() const noexcept {
        return discretePopSum >= 0 || smallPriority >= 0 || ohToUInt >= 0 ||
               wideByteNonZero >= 0 || matrixSimd >= 0 ||
               maskedPopMatrix >= 0 || reductionTile >= 0;
    }

    bool operator==(const LocalMember&) const = default;
};

struct LocalCache {
    core::ValueId value;
    std::size_t member = 0;
    std::size_t guard = noNode;
    std::vector<core::OperationId> consumers;

    bool operator==(const LocalCache&) const = default;
};

using LocalValues = std::unordered_set<core::ValueId, core::ValueIdHash>;

struct WriteGroupRun {
    std::size_t begin;
    std::size_t end;
    int64_t id;
    core::ValueId enable;
    std::vector<std::size_t> producers;

    bool operator==(const WriteGroupRun&) const = default;
};

struct SharedWriteCone {
    std::size_t firstTarget;
    std::vector<core::ValueId> enables;
    std::vector<std::size_t> targets;
    std::vector<std::size_t> producers;

    bool operator==(const SharedWriteCone&) const = default;
};

struct GuardedWrites {
    std::unordered_map<core::OperationId, std::vector<std::size_t>, core::OperationIdHash> producers;
    std::vector<WriteGroupRun> runs;
    LocalValues deferred;
    std::vector<SharedWriteCone> shared;
    LocalValues sharedValues; // Moved assignments, with declarations in the enclosing scope.

    // A moved entry-state read can depend on deferring a whole write span.
    std::size_t requiredMergeSpan = 0;

    bool operator==(const GuardedWrites&) const = default;
};

struct LocalNode {
    std::vector<LocalMember> members;
    std::vector<LocalExpression> expressions;
    std::vector<LocalDiscretePopSum> discretePopSums;
    std::vector<LocalSmallPriority> smallPriorities;
    std::vector<LocalOhToUInt> ohToUInts;
    std::vector<LocalWideByteNonZero> wideByteNonZeros;
    std::vector<LocalMatrixSimd> matrixSimds;
    std::vector<LocalMaskedPopMatrix> maskedPopMatrices;
    std::vector<LocalReductionTile> reductionTiles;
    std::unordered_map<core::ValueId, core::ValueId, core::ValueIdHash> aliases;
    std::unordered_map<core::OperationId, std::vector<core::OperationId>,
                       core::OperationIdHash> provenanceAliases;
    std::vector<LocalCache> loads;
    std::vector<LocalCache> conditions;
    std::shared_ptr<const GuardedWrites> guards;

    core::ValueId canonical(core::ValueId value) const {
        const auto found = aliases.find(value);
        return found != aliases.end() ? found->second : value;
    }

    const LocalExpression* expression(const LocalMember& member) const {
        return member.expression >= 0 ? &expressions.at(member.expression) : nullptr;
    }

    const LocalDiscretePopSum* discretePopSum(const LocalMember& member) const {
        return member.discretePopSum >= 0 ? &discretePopSums.at(member.discretePopSum) : nullptr;
    }

    const LocalSmallPriority* smallPriority(const LocalMember& member) const {
        return member.smallPriority >= 0 ? &smallPriorities.at(member.smallPriority) : nullptr;
    }

    const LocalOhToUInt* ohToUInt(const LocalMember& member) const {
        return member.ohToUInt >= 0 ? &ohToUInts.at(member.ohToUInt) : nullptr;
    }

    const LocalWideByteNonZero* wideByteNonZero(const LocalMember& member) const {
        return member.wideByteNonZero >= 0 ? &wideByteNonZeros.at(member.wideByteNonZero) : nullptr;
    }

    const LocalMatrixSimd* matrixSimd(const LocalMember& member) const {
        return member.matrixSimd >= 0 ? &matrixSimds.at(member.matrixSimd) : nullptr;
    }

    const LocalMaskedPopMatrix* maskedPopMatrix(const LocalMember& member) const {
        return member.maskedPopMatrix >= 0 ? &maskedPopMatrices.at(member.maskedPopMatrix) : nullptr;
    }

    const LocalReductionTile* reductionTile(const LocalMember& member) const {
        return member.reductionTile >= 0 ? &reductionTiles.at(member.reductionTile) : nullptr;
    }

    bool operator==(const LocalNode& rhs) const {
        return members == rhs.members && expressions == rhs.expressions &&
               discretePopSums == rhs.discretePopSums &&
               smallPriorities == rhs.smallPriorities &&
               ohToUInts == rhs.ohToUInts &&
               wideByteNonZeros == rhs.wideByteNonZeros &&
               matrixSimds == rhs.matrixSimds &&
               maskedPopMatrices == rhs.maskedPopMatrices &&
               reductionTiles == rhs.reductionTiles &&
               aliases == rhs.aliases &&
               loads == rhs.loads && conditions == rhs.conditions &&
               ((!guards && !rhs.guards) || (guards && rhs.guards && *guards == *rhs.guards));
    }
};

struct LocalStats {
    std::size_t members = 0;
    std::size_t maskElisions = 0;
    std::size_t cse = 0;
    std::size_t copy = 0;
    std::size_t dead = 0;
    std::size_t loadElisions = 0;
    std::size_t conditionElisions = 0;
    std::size_t selectLogic = 0;
    std::size_t selectChains = 0;
    std::size_t knownConstants = 0;
    std::size_t knownMasks = 0;
    std::size_t knownIdentities = 0;
    std::size_t knownSelects = 0;
    std::size_t wideSlices = 0;
    std::size_t aggregateReads = 0;
    std::size_t rowReadsElided = 0;
    std::size_t projectedReads = 0;
    std::size_t aggregateWrites = 0;
    std::size_t discretePopSums = 0;
    std::size_t smallPriorities = 0;
    std::size_t ohToUInts = 0;
    std::size_t wideByteNonZeros = 0;
    std::size_t wideByteNonZeroLanes = 0;
    std::size_t matrixSimds = 0;
    std::size_t matrixSimdOutputs = 0;
    std::size_t sharedPermMatrices = 0;
    std::size_t maskedPopMatrices = 0;
    std::size_t maskedPopMatrixOutputs = 0;
    std::size_t reductionTiles = 0;
    std::size_t reductionTileTerms = 0;

    LocalStats& operator+=(const LocalStats& rhs);
    bool operator==(const LocalStats&) const = default;
};

struct LocalPlan {
    LocalOptions options;
    std::vector<LocalNode> nodes;
    LocalStats stats;
    std::array<LocalStats, 3> byKind;
    std::array<LocalStats, 2> byEvent;
};

LocalPlan buildLocalPlan(const core::Graph& graph, const Schedule& schedule,
                         const LocalOptions& options, std::size_t threads);

} // namespace wolvrix::lib::transform::partition

#endif
