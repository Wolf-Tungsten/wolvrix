#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_HPP

#include "transform/grhsim-guide/model.hpp"
#include "transform/grhsim-partition/decode.hpp"
#include "transform/grhsim-partition/mtask.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <array>
#include <cstddef>
#include <iosfwd>
#include <limits>
#include <map>
#include <memory>

namespace wolvrix::lib::transform::partition {

using NodeId = std::size_t;
using Gate = std::vector<core::OperationId>;
inline constexpr NodeId noNode = static_cast<NodeId>(-1);
inline constexpr std::size_t defaultCapacity = 64;
inline constexpr std::size_t defaultBoundaryCost = 4;
inline constexpr std::size_t defaultWakeCost = 1;
inline constexpr std::size_t defaultFixedCost = 0;
inline constexpr std::size_t defaultSplitActivityMinMembers = 4;
inline constexpr double defaultSplitSharedBudget = 0.01;
inline constexpr std::size_t costPartitionBoundaryCost = 8;
inline constexpr std::size_t costPartitionFixedCost = 40;
inline constexpr std::size_t serialEventFixedCost = 160;
inline constexpr std::size_t parallelEventFixedCost = 96;
inline constexpr double defaultDuplicateEpsilon = 0.0;
inline constexpr std::string_view checkpointMetadata = "grhsim.partition.schedule";
inline constexpr std::string_view statsVersion = "grhsim-partition-stats-v1";

enum class Cone { Declaration, Event, Output, Compute };
enum class NodeKind { Combinational, Write, Call };
enum class PartitionMode { Legacy, Equal, Adjacent, Graph, Pack, Semantic, EventTwoLayer };

enum class ThreadsDpi : uint8_t { None, All };
enum class EventKind { Empty, Gate, Top };

struct Event {
    EventKind kind;
    Gate detectors;

    bool operator==(const Event&) const = default;
};

inline constexpr uint32_t noSemanticOwner = UINT32_MAX;

struct Node {
    // In EventTwoLayer these are a temporary projection for legacy statistics only.
    NodeKind kind = NodeKind::Combinational;
    Gate gate; // Empty denotes the always-true gate.
    std::vector<core::OperationId> members; // Execution order after orderGraph.
    std::optional<std::size_t> decodeFamily = std::nullopt; // Legacy exclusive decoder.
    std::size_t oversizedSemanticRoots = 0; // One oversized pre-pack cluster, or zero.
    std::optional<Event> snEvent = std::nullopt;
    std::vector<std::size_t> decodeFamilies; // EventTwoLayer only, in schedule family order.
};

struct Cones {
    std::unordered_map<core::OperationId, Cone, core::OperationIdHash> operations;
    std::vector<core::OperationId> event;
    std::vector<core::OperationId> output;
    std::vector<core::ValueId> visible;
    std::vector<core::ValueId> outputPublications;
    std::vector<uint8_t> outputRecomputable;
    bool outputPhaseLocal = false;
    bool activityDrivenOutputs = false;
};

bool isOutputPhaseRecomputable(const Cones& cones, core::OperationId operation) noexcept;

struct State {
    core::OperationId declaration;
    std::vector<NodeId> readers;
    std::vector<NodeId> writers; // Every writer activates the other entries.
    std::vector<core::OperationId> nba; // In increasing writerOrder.
};

struct Boundary {
    core::ValueId value;
    NodeId producer = noNode; // Input, event, output or other external value.
    std::vector<NodeId> consumers;
    bool event = false;
    bool output = false;
    bool nba = false;
};

struct Copy {
    core::OperationId original;
    core::OperationId copy;
    NodeId destination;
};

using WakeSources = std::array<uint64_t, 4>;
void addSource(WakeSources& set, uint32_t index, bool state);
void includeSources(WakeSources& into, const WakeSources& from);
std::size_t sourceWeight(const WakeSources& left, const WakeSources& right);

struct SameActivityMetrics {
    std::size_t before = 0;
    std::size_t after = 0;
    std::size_t adjacentPairs = 0;
    std::size_t alreadyTogether = 0;
    std::size_t broughtTogether = 0;
    std::size_t protectedOwner = 0;
    std::size_t mixedNeed = 0;
    std::size_t effectInterval = 0;
    std::size_t capacity = 0;
    std::size_t reservedCapacity = 0;
    std::size_t alternatePath = 0;
};

struct SplitActivityMetrics {
    std::map<std::size_t, std::size_t> signatures;
    std::size_t nodes = 0;
    std::size_t positive = 0;
    std::size_t positiveMembers = 0;
    std::size_t rejectedCycles = 0;
    std::size_t accepted = 0;
    std::size_t acceptedMembers = 0;
    std::size_t addedNodes = 0;
    long double companionWorkSaved = 0;
    long double extraEntries = 0;
    long double extraTransfers = 0;
};

struct EventContractionPassMetrics {
    std::size_t attempted = 0;
    std::size_t accepted = 0;
    std::size_t sameEvent = 0;
    std::size_t finiteWidening = 0;
    std::size_t acceptedTop = 0;
    std::size_t rule1 = 0;
    std::size_t rule2Readers = 0;
    std::size_t rule2Upstream = 0;
    std::size_t cycles = 0;
    std::size_t cycleBudget = 0;
    std::size_t topWidening = 0;
    std::size_t cost = 0;
};

struct EventContractionMetrics {
    EventContractionPassMetrics mergeOut1;
    EventContractionPassMetrics mergeIn1;
    EventContractionPassMetrics mergeSiblings;
    std::size_t semanticNodes = 0;
    std::size_t supernodes = 0;
    double seconds = 0;
    std::size_t baselinePeakRssKiB = 0;
    std::size_t peakRssKiB = 0;
};

struct EventPackingCuts {
    std::size_t boxes = 0;
    std::size_t multiClusterBoxes = 0;
    std::size_t zeroSavingBoxes = 0; // Multi-cluster boxes only.
    std::size_t internalizedValues = 0;
};

struct EventPackingSavings {
    std::size_t clusterPublications = 0; // Publications with one box per B1 cluster.
    std::size_t rejectedIntervals = 0;
    EventPackingCuts unrestricted;
    EventPackingCuts selected;
};

struct EventPackingMetrics {
    std::size_t clusters = 0;
    std::size_t boxes = 0;
    std::size_t oversizedClusters = 0;
    bool structuralWakeCost = false;
    std::size_t mixedCandidates = 0;
    std::size_t mixedUpstream = 0;
    std::size_t mixedBoxes = 0;
    double b2Seconds = 0;
    double b3Seconds = 0;
    std::size_t b2PeakRssKiB = 0;
    std::size_t b3PeakRssKiB = 0;
    std::optional<EventPackingSavings> savings;
};

struct EventGuideMetrics {
    std::size_t samples = 0;
    std::size_t operations = 0;
    uint64_t rawNeedHits = 0;
    uint64_t foldedNeedHits = 0;
    uint64_t boxExecutedOps = 0;
    uint64_t crossBoxNotifications = 0;
};

struct PartitionMetrics {
    std::size_t sourceMerges = 0;
    std::size_t privateMerges = 0;
    std::size_t beneficialMerges = 0;
    std::size_t units = 0;
    std::size_t dependencyOperands = 0;
    std::size_t sourceBytes = 0;
    std::size_t expressionCandidates = 0;
    std::size_t expressionCredits = 0;
    std::size_t effectNodes = 0;
    std::size_t absorbedOperations = 0;
    std::size_t peeledWriters = 0;
    std::optional<SameActivityMetrics> sameActivity;
    std::optional<SplitActivityMetrics> splitActivityCensus;
    std::optional<SplitActivityMetrics> splitActivity;
    std::optional<EventContractionMetrics> eventContraction;
    std::optional<EventPackingMetrics> eventPacking;
    std::optional<EventGuideMetrics> eventGuide;
};

struct DuplicateOptions {
    double epsilon = defaultDuplicateEpsilon;
    std::size_t maxMembers = 4;
    std::size_t boundaryCost = defaultBoundaryCost;
    std::size_t fixedCost = 4;
    std::size_t wakeCost = defaultWakeCost;
};

struct SplitSharedMetrics {
    std::array<std::size_t, 4> coneSizes{};
    std::array<std::size_t, 4> effectSafeConeSizes{};
    std::size_t graphOperations = 0;
    std::size_t budgetOperations = 0;
    std::size_t splitValues = 0;
    std::size_t addedOperations = 0;
};

struct DuplicateCensus {
    std::size_t nodes = 0;
    std::size_t edges = 0;
    std::size_t publishedValues = 0;
};

struct DuplicateMetrics {
    DuplicateCensus before;
    DuplicateCensus after;
    std::size_t addedOperations = 0;
    std::size_t removedNodes = 0;
    std::size_t absorbedConsumers = 0;
    std::size_t scratchBytes = 0;
};

struct StructureCrossValuePacking;
struct DemandProgram {
    struct Term {
        core::OperationKind kind;
        core::OperationId state;
        core::LogicalType type;
        std::vector<std::size_t> inputs;
    };
    std::vector<Term> terms;
    std::vector<std::size_t> arguments;
};
struct DemandPlan {
    std::unordered_map<core::OperationId, DemandProgram, core::OperationIdHash> tasks;
    std::vector<core::OperationId> writers;
    std::unordered_map<core::OperationId, uint64_t, core::OperationIdHash> resetValues;
};


// Ownership is indexed by operation, then by box and declaration after packing.
// A slice has exclusive write access to its state even when it migrates.
struct StateCut {
    std::vector<uint32_t> operation, lane, owner;
    std::vector<uint64_t> closure, traffic;
    std::size_t sliceCount() const { return closure.size(); }
    std::vector<bool> exported;
    std::size_t exports = 0, copies = 0, remoteBits = 0, crossGroupBits = 0;
};

struct Schedule {
    std::shared_ptr<StateCut> stateCut;
    std::shared_ptr<DemandPlan> demand;
    Cones cones;
    std::vector<core::OperationId> units;
    // Roots index units. EventTwoLayer uses noSemanticOwner for empty-demand units.
    std::vector<uint32_t> semanticOwners;
    std::vector<Node> nodes;
    std::vector<NodeId> compute;
    std::vector<State> states; // Declaration order.
    std::vector<Boundary> boundaries;
    std::vector<Copy> copies;
    std::vector<DecodeFamily> decodeFamilies;
    std::size_t capacity = defaultCapacity;
    PartitionMode partitionMode = PartitionMode::Legacy;
    bool eventContract = false;
    bool requirePublicationSaving = false;
    bool unboundedSameSource = false;
    bool exactWakeSources = false;
    bool sameSourceAdjacent = false;
    bool topoMinCut = false;
    bool inlineCapacity = false;
    bool expressionCapacity = false;
    bool sameActivity = false;
    bool activityReservePrivate = false;
    bool splitActivity = false;
    std::size_t splitActivityMinMembers = defaultSplitActivityMinMembers;
    double epsilon = 0.0;
    std::size_t boundaryCost = defaultBoundaryCost;
    std::size_t wakeCost = defaultWakeCost;
    std::size_t fixedCost = defaultFixedCost;
    PartitionMetrics partitionMetrics;
    std::optional<DuplicateMetrics> duplicateMetrics;
    bool unboundedWrites = false;
    std::shared_ptr<const StructureCrossValuePacking> structureCrossValuePacking;
    std::size_t simThreads = 1;
    std::size_t cacheGroups = 1;
    ThreadsDpi threadsDpi = ThreadsDpi::None;
    std::optional<MTaskSchedule> mtasks;

    std::size_t capacityLimit() const
    {
        return capacity ? capacity : std::numeric_limits<std::size_t>::max();
    }
};

struct SessionSchedule {
    uint64_t designInstance;
    core::GraphId graph;
    uint64_t revision;
    Schedule schedule;
    bool verified = false;

    bool matches(const core::Graph& candidate) const noexcept {
        return designInstance == candidate.owner().instanceId() && graph == candidate.id() &&
               revision == candidate.owner().revision();
    }
};

inline std::string scheduleSessionKey(const core::Graph& graph) {
    return "grhsim.partition.schedule/" + graph.symbol();
}

struct Stats {
    std::size_t edges = 0;
    std::size_t combinational = 0;
    std::size_t writes = 0;
    std::size_t calls = 0;
    std::size_t nbaStates = 0;
    std::map<std::size_t, std::size_t> sizes;
    std::map<std::size_t, std::size_t> writeSizes;
    std::size_t writeGroups = 0;
    std::size_t groupedWrites = 0;
    std::size_t writeGroupNodes = 0;
    std::size_t mixedGroupWrites = 0;
    std::size_t singletonGroupWrites = 0;
    std::size_t nbaGroupWrites = 0;
};

struct PartitionImprovement {
    std::size_t initialNodes = 0;
    std::size_t initialEdges = 0;
    std::size_t privateMembers = 0;
    std::size_t privateNodes = 0;
    std::size_t privateEdges = 0;
    std::size_t mergedWrites = 0;
    std::size_t mergedCombinational = 0;
    std::size_t crossedCombinational = 0;
    std::size_t finalNodes = 0;
    std::size_t finalEdges = 0;
    std::size_t readBeforeWriteNodes = 0;
    std::size_t readBeforeWriteWakeEdges = 0;
};

struct WriteGrouping {
    std::size_t mergedNodes = 0;
    std::size_t capacitySplits = 0;
    std::size_t dependencySplits = 0;
    std::size_t terminalSplits = 0;
};

bool isDeclaration(core::OperationKind kind);
bool isWrite(core::OperationKind kind);
bool isRead(core::OperationKind kind);
bool isCall(core::OperationKind kind);
bool isEdgeDrivenCall(const core::Graph& graph, core::OperationId operation);
bool isEvent(core::OperationKind kind);
bool isDelayedDisplay(const core::Graph& graph, core::OperationId operation);
std::span<const core::ValueId> activityOperands(const core::Graph& graph, core::OperationId operation);
bool isInputSample(const core::Graph& graph, core::OperationId operation);
Gate eventGate(const core::Graph& graph, core::OperationId operation);
core::OperationId stateDeclaration(const core::Graph& graph, core::OperationId operation);
std::vector<core::OperationId> topologicalOperations(const core::Graph& graph);
std::vector<core::OperationId> effectTopologicalOperations(const core::Graph& graph);
std::vector<core::OperationId> orderedEffects(const core::Graph& graph);
Cones classifyCones(const core::Graph& graph, std::size_t threads, bool activityDrivenOutputs = false,
                    const guide::Model& model = {}, bool outputPhaseLocal = false);
Cones classifyConesForAnalysis(const core::Graph& graph, std::size_t threads, bool activityDrivenOutputs,
                               bool outputPhaseLocal = false);
void coarsenGraph(const core::Graph& graph, Schedule& schedule, std::size_t threads,
                  const guide::Model& model = {});
void partitionGraph(const core::Graph& graph, Schedule& schedule, std::size_t threads,
                    std::istream* profile = nullptr, const guide::Model& model = {},
                    std::ostream* semanticOwnership = nullptr, bool keepDeclared = true);
void packOrderedSemanticNodes(const core::Graph& graph, Schedule& schedule, const guide::Model& model,
                              std::span<const std::size_t> rootWeights = {});
SplitSharedMetrics splitSharedValues(core::Graph& graph, Schedule& schedule,
                                     std::optional<double> budget, guide::Model* model = nullptr, bool keepDeclared = true);
std::size_t replicateClusterInputs(core::Graph& graph, Schedule& schedule, std::size_t threads,
                                   std::size_t budget, bool keepDeclared);
void splitEventWriteData(core::Graph& graph, Schedule& schedule, double epsilon, std::size_t threads, bool keepDeclared = true);
void duplicateGraph(core::Graph& graph, Schedule& schedule, const DuplicateOptions& options,
                    std::size_t threads, std::ostream* decisions = nullptr,
                    const guide::Model& model = {}, bool keepDeclared = true);
WriteGrouping orderGraph(core::Graph& graph, Schedule& schedule, std::size_t threads,
                         const guide::Model& model = {});
PartitionImprovement optimizeOrderedGraph(const core::Graph& graph, Schedule& schedule,
                                          std::size_t threads, const guide::Model& model = {});
void buildBoundaries(const core::Graph& graph, Schedule& schedule, std::size_t threads);
std::vector<std::string> verifySchedule(const core::Graph& graph, const Schedule& schedule,
                                        std::size_t threads);

enum class EventCheck { Ownership, Rule1, Rule2, Rule3, Activation, TwoLayer };

struct EventVerification {
    std::array<std::size_t, 6> counts{};
    std::map<std::pair<EventCheck, std::string>, std::size_t> reasons;
    std::vector<std::string> diagnostics;
    std::size_t topToGate = 0;
    std::size_t legacyTopToGate = 0;
    std::size_t legacyTopToGateViolations = 0;
    std::size_t diagnosticLimit = std::numeric_limits<std::size_t>::max();
    bool hasSemanticOwnership = false;

    void add(EventCheck check, std::string_view reason, std::string detail);
};

EventVerification verifyScheduleEvents(const core::Graph& graph, const Schedule& schedule,
                                       std::size_t diagnosticLimit = std::numeric_limits<std::size_t>::max());
Stats collectStats(const core::Graph& graph, const Schedule& schedule);

Schedule readSchedule(const core::Graph& graph);
void publishSchedule(core::Graph& graph, const Schedule& schedule);
void setEventNodeLegacyFields(const core::Graph& graph, Node& node);
void requireLegacyEventProjection(const core::Graph& graph, const Schedule& schedule);
std::unique_ptr<core::Pass> makePartitionPass(std::string_view name,
                                          std::span<const std::string_view> arguments,
                                          std::string& error);

} // namespace wolvrix::lib::transform::partition

#endif
