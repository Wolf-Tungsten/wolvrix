#ifndef WOLVRIX_TRANSFORM_GRHSIM_EMIT_SHAPE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EMIT_SHAPE_HPP

#include "transform/grhsim-partition/partition.hpp"
#include "transform/grhsim-partition/local.hpp"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::emit {

inline constexpr std::size_t activityWordBits = 64;
inline constexpr std::size_t inlineActivityWords = 8;
inline constexpr bool defaultInlineLimits = false;
inline constexpr bool defaultActivityWordRegisters = false;
inline constexpr bool defaultElidePerfCounters = true;
// Limit layout expansion and costly arithmetic, independently of _BitInt storage.
inline constexpr int32_t nativeWidthLimit = 131'072;
// Bound the number of lane expressions emitted for a layout conversion.
inline constexpr int32_t inlineReadLanes = 16;

struct PublicationStats {
    std::size_t forwardSites = 0; // Sites with both directions count in both.
    std::size_t backwardSites = 0;
    std::size_t forwardTargets = 0;
    std::size_t backwardTargets = 0;
    std::size_t eventResampleSites = 0;
    std::size_t backwardStateSites = 0;
    std::size_t reactivateSites = 0;
    std::size_t againStateCandidates = 0;
    std::size_t againStateSites = 0;
    std::size_t againBoundaryCandidates = 0;
    std::size_t againBoundarySites = 0;
};

struct StateTransfers {
    struct Entry {
        std::size_t index = partition::noNode;
        std::string dirty, bit, current, pending;
        std::vector<std::string> commit;
        bool single = false;
    };
    struct Run {
        std::size_t begin, count;
        std::string state, pending;
    };
    struct Worker {
        std::vector<std::size_t> states;
        std::vector<Run> scalars;
    };
    struct ShadowCopy {
        std::size_t state = partition::noNode; // canonical index into schedule.states
        std::uint32_t sourceLane = 0;          // cut.transferOwner(state) in [0..SliceCount)
        std::uint32_t sourceBit = 0;           // transfers.entries[state].index (worker-relative)
        std::uint32_t dstIsland = 0;           // destination logical island [0..islandCount)
        std::uint32_t writerLane = 0;          // unique p3_pull writer lane in dst's physical CCD
        std::uint32_t srcPool = 0;             // pool id of grh_state_<srcPool>
        std::uint32_t srcCell = 0;             // element index in grh_state_<srcPool>[srcCell]
        std::uint32_t shadowPool = 0;          // pool id of grh_shadow_<shadowPool>
        std::uint32_t shadowCell = 0;          // element index in grh_shadow_<shadowPool>[shadowCell]
        std::uint32_t bytes = 0;               // approximate byte size
        bool isArray = false;                  // !state.type.shape.empty()
        bool rollbackAnchor = false;           // true for exactly one copy per exported state
    };
    struct ShadowPlan {
        std::vector<ShadowCopy> copies;        // sorted by (writerLane, sourceLane, sourceBit)
        bool allRemoteReadsShadowed = false;   // true iff 100% of remote-read exported states are shadowed
        bool allExportsHaveAnchor = false;     // true iff 100% of exported states (!ports[s].empty()) have an anchor
        bool eventWritesShadowed = false;      // true iff Event cone writes any shadowed state
    };
    std::vector<Worker> workers;
    std::vector<Entry> entries;
    std::unordered_map<core::OperationId, std::vector<std::string>, core::OperationIdHash> logs;
    ShadowPlan shadowPlan;
    const Entry* find(std::size_t state) const {
        return entries[state].index == partition::noNode ? nullptr : &entries[state];
    }
};

struct ActivityPlan {
    std::shared_ptr<StateTransfers> transfers;
    const StateTransfers::Entry* transfer(std::size_t state) const {
        return transfers ? transfers->find(state) : nullptr;
    }
    std::shared_ptr<const partition::DemandPlan> demand;
    struct WordMask {
        std::size_t word = 0;
        std::uint64_t mask = 0;
        std::uint64_t backward = 0; // Event mode: only previously scanned Top targets.

        auto operator<=>(const WordMask&) const = default;
    };
    struct ValueRow {
        std::vector<WordMask> words;
        std::size_t fallback = partition::noNode;
        bool readsProducer = false;
        bool eventResample = false;
    };
    struct StateWordMask {
        std::size_t word = 0;
        std::uint64_t readers = 0;
        std::uint64_t writers = 0;

        bool operator==(const StateWordMask&) const = default;
    };
    struct StateRow {
        std::size_t begin = 0;
        std::size_t count = 0;
        std::size_t tableBegin = partition::noNode;
        bool eventResample = false;
    };
    struct ValueTableRow {
        std::vector<WordMask> words;
        bool backward = false;
    };
    using Blocks = std::vector<std::size_t>;
    struct Notification {
        std::vector<WordMask> words;
        bool state = false;
        bool readsProducer = false;
        bool eventResample = false;
        bool notifyOutput = false;
        Blocks eventBlocks, outputBlocks, portBlocks;

        auto operator<=>(const Notification&) const = default;
    };
    struct ChangeGroup {
        Notification target;
        std::vector<core::OperationId> operations;
        bool allCommits = false; // Every site commits inside a change branch.

        bool operator==(const ChangeGroup&) const = default;
    };
    struct NodePublications {
        std::vector<ChangeGroup> groups;
        std::vector<WordMask> words;
        std::vector<std::size_t> valueRows;
        std::vector<std::size_t> stateRows;
        std::vector<core::OperationId> reactivateSites;
    };

    std::vector<std::size_t> slots; // Compute position by stage-two node.
    // Only these boundary indices wake a sticky sink. State writer bits are retained.
    using StickyEnables = std::unordered_map<partition::NodeId, std::vector<std::size_t>>;
    StickyEnables stickyEnable;
    std::vector<std::uint64_t> topWordMask; // Event mode only, indexed by activity word.
    std::unordered_set<core::ValueId, core::ValueIdHash> eventInputs;
    using ValueBlocks = std::unordered_map<core::ValueId, Blocks, core::ValueIdHash>;
    using StateBlocks = std::unordered_map<std::size_t, Blocks>;
    ValueBlocks eventValueBlocks;
    StateBlocks eventStateBlocks;
    std::size_t eventBlockCount = 0;
    struct EventLane {
        std::size_t firstWord, count;
    };
    std::vector<EventLane> eventLanes; // Shared prefix, then private sequences.
    ValueBlocks outputValueBlocks, outputPortBlocks;
    StateBlocks outputStateBlocks;
    std::unordered_set<core::ValueId, core::ValueIdHash> outputDefinitions;
    std::size_t outputBlockCount = 0;
    std::size_t afterOutputBatchCount = 0;
    std::vector<ValueRow> values; // Indexed by stage-two boundary.
    std::vector<StateRow> states; // Indexed by stage-two state.
    std::vector<StateWordMask> stateWords; // Sorted word masks within each state row.
    std::unordered_map<core::OperationId, std::vector<StateWordMask>, core::OperationIdHash> leafReaders;
    // Large leaf rows follow the declaration rows, in first-write order.
    std::vector<core::OperationId> leafTables;
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> leafTableOffsets;
    struct ReaderBits {
        // One bit per source bit up to 64 bits, then one bit per 64-bit limb.
        std::uint64_t used;
        std::size_t word;
        std::uint64_t readers;
    };
    struct BitFilter {
        bool limbs = false;
        std::vector<ReaderBits> groups;
    };
    using BitFilters = std::unordered_map<std::size_t, BitFilter>;
    BitFilters valueFilters, stateFilters;
    std::string publishFiltered(const BitFilter& filter, WordMask target, std::size_t slot,
                                std::span<const WordMask> aggregates, std::string_view frame) const;
    std::size_t stateTableEntries = 0;
    std::vector<ValueTableRow> valueFallbacks;
    std::vector<NodePublications> nodePublications; // Event-mode box tails, indexed by node ID.
    PublicationStats publications;
    bool eventTwoLayer = false;
    bool gsimByteDispatch = false;
    bool parallel = false;
    std::vector<bool> orderedByte;
    std::vector<std::size_t> taskEnd; // Exclusive MTask end for each dense slot.
    // Notifications use topological words. A byte straddling an MTask
    // boundary has one disjoint physical part per consuming task.
    struct TaskByte {
        std::size_t offset = 0;
        std::size_t next = 0;
        unsigned mask = 0;
        bool operator==(const TaskByte&) const = default;
    };
    std::vector<TaskByte> taskBytes;
    std::vector<std::size_t> byteBySlot;
    std::size_t byteIndex(std::size_t slot) const {
        return byteBySlot.empty() ? slot / 8 : byteBySlot.at(slot);
    }
    std::unordered_map<core::OperationId, std::uint32_t, core::OperationIdHash> effectRank;
    std::string countPerf(std::string_view field) const;
    std::string rearm(std::size_t slot) const;
    std::string requestFlag(std::string field, std::string condition = {}) const;
    bool preciseRoundContinuation = false;
    bool observableEventPulses = false;
    bool dynamicCounts = false;
    bool activityWordRegisters = defaultActivityWordRegisters;
    bool perfCounters = !defaultElidePerfCounters;

    enum class HotMode : std::uint8_t { EventDriven = 0, GuardedGroup = 1, DirectFastPure = 2 };
    enum class DirectKind : std::uint8_t { None = 0, DominantOnly = 1, FastWithFallback = 2, AllEligible = 3 };
    struct HotNodePlan {
        HotMode mode = HotMode::EventDriven;
        DirectKind direct = DirectKind::None;
        std::uint32_t task = UINT32_MAX;
        std::uint32_t group = UINT32_MAX;
        bool permanentlyDeadActivity = false;
    };
    struct HotByte {
        std::uint8_t ownedMask = 0;
        std::uint8_t permanentlyDirect = 0;
        std::uint8_t fastDirect = 0;
        std::uint8_t guardLeaders = 0;
        std::uint8_t guardFollowers = 0;
        std::uint8_t liveActivity = 0;
    };
    struct GuardGroup {
        std::uint32_t task = 0;
        std::uint32_t firstSlot = 0;
        std::uint32_t memberCount = 0;
        std::uint32_t physicalByte = 0;
        std::uint8_t leaderBit = 0;
        std::uint8_t memberMask = 0;
    };
    struct HotPlan {
        core::OperationId dominantDetector{};
        std::string dominantGate;
        std::vector<HotNodePlan> nodes;
        std::vector<HotByte> bytes;
        std::vector<GuardGroup> groups;
        std::vector<std::uint64_t> deadWordMask;
        std::vector<std::size_t> guardLeaderSlot;
        std::unordered_set<std::size_t> pullFallbackRows;
        std::unordered_set<std::size_t> pullBoundaries;
        std::size_t directNodes = 0;
        std::size_t deadBytes = 0;
        std::size_t guardedGroups = 0;
        std::size_t guardedMembers = 0;
        std::size_t elidedValueComparisons = 0;
    };
    std::optional<HotPlan> hotPlan;
    // Per-supernode wake probabilities in [0, 1] from grhsim-guide (empty when unguided).
    std::vector<float> nodeWakeBlend;
    std::vector<float> nodeWakeMax;

    WordMask effectiveWordMask(WordMask raw) const;
    bool fallbackHasLiveConsumers(std::size_t row) const;
    bool valueNeedsActivity(std::size_t boundary) const;

    bool indexedWords() const { return eventTwoLayer && !gsimByteDispatch && slots.size() > activityWordBits; }
    std::string dirtyEventValue(core::ValueId value, std::string_view maskExpr = {}) const;
    std::string dirtyAllEvents() const;
    bool incrementalOutput() const { return outputBlockCount || afterOutputBatchCount; }
    bool hasOutputDirty(core::ValueId value) const;
    std::string dirtyOutputValue(core::ValueId value, bool inOutput = false, std::string_view maskExpr = {}) const;
    std::uint64_t againMask(std::size_t word, std::uint64_t mask, std::size_t publisher) const;
    std::string bytePublicationArguments(std::size_t publisherSlot) const;
    std::string markActive(std::string_view word, std::string_view mask) const;
    // target.mask bounds the bits that the runtime expression can set.
    std::string markComputeActive(WordMask target, std::string_view mask, std::size_t publisherSlot) const;
    bool byteDispatch() const { return gsimByteDispatch && !dynamicCounts; }
    bool byteAccumulator(WordMask target) const;
    std::string flushAccumulator(WordMask target, std::string_view name, std::size_t slot) const;
    std::string publishWord(WordMask target, std::size_t slot, std::span<const WordMask> aggregates,
                            std::string_view frame, std::string_view maskExpr = {},
                            std::string_view changeBit = {}) const;
    std::string markDecoderActive(std::span<const WordMask> words, std::size_t publisherSlot) const;
    std::string accumulate(std::size_t publisher, std::size_t word, std::string_view mask,
                           std::string_view frame) const;
    static std::string changeName(std::size_t slot, std::size_t group);
    std::string flushChange(const NodePublications& plan, std::size_t slot, std::size_t group,
                            std::string_view frame) const;
    std::string valueChanged(std::size_t boundary) const;
    std::string valueTableChanged(std::size_t row, std::size_t publisherSlot = partition::noNode) const;
    std::span<const WordMask> valueMasks(std::size_t boundary) const;
    std::span<const StateWordMask> stateMasks(std::size_t state, core::OperationId write = {}) const;
    WordMask stateMask(const StateWordMask& word, std::size_t writerSlot) const;
    std::string stateChanged(std::size_t state, std::size_t writerSlot,
                             std::span<const WordMask> aggregatedWords = {},
                             std::string_view frame = {}, core::OperationId write = {},
                             std::string_view maskExpr = {}, std::string_view changeBit = {}) const;
};

struct Statement {
    struct ValueSite {
        std::size_t line;
        core::ValueId value;
    };

    core::OperationId operation; // Empty for port and runtime scaffolding.
    std::string code;
    // Table-driven batches represent several consecutive scheduled operations.
    std::vector<core::OperationId> additionalOperations = {};
    core::ValueId servedValue = {};
    std::vector<ValueSite> valueSites = {};
    std::vector<core::OperationId> provenanceOperations = {};
    std::optional<std::size_t> decodeFamily = std::nullopt;
    core::OperationId commitWrite = {}; // Last port of an ordered scalar commit.
};

struct FixedPointShape {
    core::OperationId operation;
    std::string name;
    std::string diagnostic; // Quoted C++ literal.
    std::vector<Statement> body; // Each statement takes a bool& changed.
};

struct ReadShapeStats {
    std::size_t directElementReads = 0;
    std::size_t inlineRowReads = 0;
    std::size_t borrowedRowReads = 0;
    std::size_t nativePack = 0;
    std::size_t nativeUnpack = 0;
    std::size_t nativeArraySlices = 0;
};

struct DecodeShape {
    enum class Lookup { Offset, SlotTable, HashedSlots, SparseTree };
    struct Branch {
        std::uint64_t bit;
        std::size_t zero;
        std::size_t one;
    };
    struct Row {
        std::size_t resultSlot = 0;
        std::size_t wordEnd = 0;
        bool eventResample = false;
    };

    partition::NodeId node = partition::noNode;
    std::string input;
    std::string resultPool;
    std::size_t resultBase = 0;
    std::vector<Row> rows;
    std::vector<ActivityPlan::WordMask> words;
    Lookup lookup = Lookup::Offset;
    std::uint64_t first = 0;
    std::uint64_t span = 0;
    std::uint64_t multiplier = 0;
    std::vector<std::uint32_t> slots;
    std::vector<Branch> branches;
};

struct SampleObject {
    std::string category;
    int32_t bits;
    int32_t leafBits;
    std::string key;
    std::string name;
    std::string reason;
};

struct SamplingShape {
    std::vector<SampleObject> objects;
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> states;
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> effects;
    std::unordered_map<core::ValueId, std::size_t, core::ValueIdHash> inputs;
    std::unordered_map<core::ValueId, std::size_t, core::ValueIdHash> sources;
    std::vector<Statement> baselines;
    std::vector<Statement> finalStates;
};

struct StateTracePlan {
    struct Input {
        std::string name;
        std::string member;
        std::uint32_t width = 0;
    };
    struct State {
        std::string symbol;
        core::LogicalType type;
        std::size_t pool = 0;
        std::size_t slot = 0;
    };

    std::vector<Input> inputs;
    std::vector<State> states;
    std::size_t poolCount = 0;
};

struct BackdoorPlan {
    static constexpr std::size_t statesPerShard = 16384;
    struct State {
        std::string path;
        core::OperationId declaration;
        core::LogicalType type;
        std::size_t pool;
        std::size_t slot;
    };

    std::string graph;
    std::vector<State> states; // Sorted by path and declaration. The index is the public ID.
    std::size_t poolCount = 0;
    std::size_t deferredOutputs = 0;
};

struct GuardedPlan {
    bool fast = false;
    bool fallback = false;
    std::vector<std::string> inputs, masks, outputs;
};

struct Shape {
    struct PrimaryClock {
        std::string port, cell, unchanged;
        std::string rising, falling, history;
        bool defer = false;
    };
    std::optional<PrimaryClock> primaryClock;
    std::vector<std::string> nbaTriggers;
    struct BankRow { std::size_t state; std::string fire, clear, cell, delta; std::uint64_t resetValue; };
    std::vector<BankRow> bank;
    GuardedPlan guarded;
    bool randomInit = false;
    bool residualX = false;
    bool packedLogic = false;
    bool logicDpi = false;
    struct PrivateWrites {
        struct Control {
            std::string cell;
            bool high;
            bool operator==(const Control&) const = default;
        };
        std::size_t flushBeforeClose = partition::noNode;
        std::string index, other;
        // Checked inside a shared mask helper only. Never gate dispatch.
        std::vector<Control> controls;
        std::uint64_t first = 0, end = 0;
    };
    struct NodeSegments {
        std::vector<std::size_t> ends; // Statement offsets, in execution order.
        std::vector<std::string> fields; // Caller-local storage shared by the segments.
        // Empty, or one entry per leaf. A nonempty entry is a previously sampled frame bool.
        std::vector<std::string> callGuards;
        std::optional<std::size_t> taskEnableBoundary;
    };
    struct OutputPort {
        enum class Source { Input, Event, Compute };
        core::ValueId value;
        std::string member;
        Source source;
        bool direct = false;
    };

    struct Rewrites {
        std::size_t elementConcats = 0;
        std::size_t elementConversions = 0;
        std::size_t guardedValues = 0;
        std::size_t writeGroups = 0;
        std::size_t writeGroupRuns = 0;
        std::size_t groupedWrites = 0;
        std::size_t scalarChangeCheckedWrites = 0;
        std::size_t arrayChangeCheckedWrites = 0;
        std::size_t decodeFamilies = 0;
        std::size_t decodeComparisons = 0;
        ReadShapeStats reads;
    } rewrites;
    std::string className;
    std::string fileStem;
    std::vector<std::string> publicMembers;
    std::vector<std::string> members;
    std::unordered_set<std::string> bytePools;
    std::vector<std::string> declarations;
    std::string decodeDictDefinitions;
    std::vector<std::string> initializeBytes; // All real slots active, trailing padding clear.
    std::vector<Statement> initialize;
    std::vector<Statement> randomizeInitialX;
    std::vector<Statement> input;
    std::vector<Statement> event;
    std::vector<std::size_t> eventBlockEnds;
    std::vector<Statement> output;
    std::vector<std::size_t> outputBlockEnds;
    std::vector<Statement> afterOutput;
    std::vector<OutputPort> outputPorts; // Populated for activity-driven output publication.
    std::vector<Statement> dumpState;
    bool waveform = false;
    std::vector<std::string> waveformPorts;
    std::vector<std::vector<Statement>> nodes; // Indexed by partition node ID.
    std::vector<NodeSegments> nodeSegments;
    std::unordered_map<partition::NodeId, PrivateWrites> privateWrites;
    // A sticky writer may filter a snapshot only after the whole live mask
    // has been rearmed. It cannot be used as a private tail prefilter.
    std::unordered_map<partition::NodeId, PrivateWrites> stickyWrites;
    std::size_t segmentMaxOps = 0; // Also bounds ordered scalar write spans.
    std::vector<std::size_t> nodeDispatchStatements; // Statement count before local rewrites.
    std::vector<std::uint8_t> nodeUsesActivityTables;
    std::vector<std::string> nodePrologues; // Per-node activity-mask declarations.
    std::vector<std::string> nodeEpilogues; // Per-node coalesced activity updates.
    std::vector<std::vector<Statement>> nba; // Indexed by partition state ID.
    std::vector<std::uint32_t> nbaOwnerThread; // Optional owning thread per state for distributed NBA.
    struct SparseCommitEntry {
        std::size_t stateIndex = 0;
        core::OperationId declaration{};
        core::OperationId writeOp{};
        std::uint8_t widthClass = 3; // 0=U8, 1=U16, 2=U32, 3=U64
        std::uint32_t bitWidth = 1;
        std::uint32_t ownerLane = 0;
        std::uint32_t ownerCcd = 0;
        std::uint32_t anchorTask = UINT32_MAX;
        std::uint32_t slotInOwner = 0;
        std::uint32_t dirtyWord = 0;
        std::uint64_t dirtyBit = 0;
        std::uint32_t localTypedIndex = 0;
        std::uint32_t logicalNextPoolIndex = 0;
        bool allowChangeFilter = true;
        std::string stageCode;
        std::string commitCode;
    };
    struct SparseLaneLayout {
        std::uint32_t lane = 0;
        std::uint32_t ccd = 0;
        std::uint32_t stateCount = 0;
        std::uint32_t dirtyWords = 0;
        std::array<std::uint32_t, 4> typedCounts{};
        std::vector<std::uint32_t> entryIndices;
    };
    struct SparseCommitLowering {
        bool enabled = false;
        bool dynamicMaskEnabled = true;
        bool changeFilterEnabled = true;
        bool inlineCommitEnabled = false;
        core::ValueId fireValue{};
        std::string fireExpr;
        std::vector<SparseCommitEntry> entries;
        std::vector<SparseLaneLayout> lanes;
        std::vector<std::vector<std::uint32_t>> byAnchor;
        std::vector<std::uint8_t> isSparseState;
        std::vector<std::uint8_t> isBankState;
        std::vector<std::uint8_t> isLegacyState;
        std::size_t simThreads = 1;
        std::size_t numCcds = 1;
    };
    std::optional<SparseCommitLowering> sparseCommit;
    bool allNbaEventGated = false;
    std::vector<std::string> nodeGates; // C++ predicates indexed by node ID.
    std::vector<core::ValueId> boundaryValues; // Stage-two boundary order.
    std::unordered_map<core::ValueId, std::string, core::ValueIdHash> stringLiterals;
    std::vector<std::string> boundarySlots; // Persistent cells in boundary order, empty for string literals.
    std::vector<std::pair<core::ValueId, std::string>> outputValueSlots; // Output definitions and imports with storage.
    std::vector<std::pair<core::OperationId, std::string>> eventDetectorSlots;
    std::vector<FixedPointShape> fixedPoints;
    std::vector<DecodeShape> decodeFamilies; // Stage-two family order.
    std::optional<SamplingShape> sampling;
    std::optional<BackdoorPlan> backdoor;
    std::optional<StateTracePlan> stateTrace;
    ActivityPlan activity;
    int32_t maxNativeWidth = 0;
    bool deferredOutputs = false;
};

} // namespace wolvrix::lib::transform::emit

#endif
