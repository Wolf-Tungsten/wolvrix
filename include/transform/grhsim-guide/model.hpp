#ifndef WOLVRIX_TRANSFORM_GRHSIM_GUIDE_MODEL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_GUIDE_MODEL_HPP

#include "core/transform.hpp"
#include "transform/grhsim-cost/contract.hpp"
#include "transform/grhsim-guide/calibration.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wolvrix::lib::transform::partition {
class EventAnalysis;
struct Event;
}

namespace wolvrix::lib::transform::guide {

struct BitView {
    // Sample i is bit i % 64 of word i / 64. Unused high bits are ignored.
    // The span must cover all samples.
    std::span<const std::uint64_t> words;
    std::size_t samples = 0;
};

// Zero samples represent one virtual cycle in which every record is active.
// Both operands of a binary query must refer to the same sampling window.
std::size_t count(BitView bits) noexcept;
std::size_t countOr(BitView lhs, BitView rhs) noexcept;
std::size_t countAndNot(BitView lhs, BitView rhs) noexcept;
std::size_t countAnd(BitView lhs, BitView rhs) noexcept;
double frequency(std::size_t activeCycles, std::size_t samples) noexcept;

enum class ModelSource : std::uint8_t {
    Empty = 0,
    Profile = 1,
    Predefined = 2,
    BoolDiff = 3,
};

enum class GuideUse : std::uint8_t {
    Full = 0,
    PlacementOnly = 1,
};

struct WeightedTraceSpec {
    std::filesystem::path path;
    double weight = 1.0;
};

struct TargetTopology {
    std::uint32_t simThreads = 0;  // 0 = unspecified (preserve legacy behavior).
    std::uint32_t ccdCount = 1;
    std::uint32_t coresPerCcd = 8;
    double tscGHz = 2.40;
    // Phase-2 calibrated EPYC 9654 hardware priors (TSC ticks).
    double localRmwTicks = 6.0;
    double intraCcdRmwTicks = 168.0;
    double crossCcdRmwTicks = 456.0;
    double localDispatchTicks = 24.0;
    double intraCcdLineReadTicks = 144.0;
    double crossCcdLineReadTicks = 432.0;

    static TargetTopology forThreads(std::uint32_t threads, std::uint32_t coresPerCcdIn = 0) noexcept
    {
        TargetTopology t;
        t.simThreads = threads;
        t.coresPerCcd = std::max<std::uint32_t>(1, coresPerCcdIn ? coresPerCcdIn : threads);
        t.ccdCount = (threads == 0) ? 1u : std::max<std::uint32_t>(1u, (threads + t.coresPerCcd - 1u) / t.coresPerCcd);
        return t;
    }

    bool isSingleCcd() const noexcept { return simThreads > 0 && ccdCount <= 1; }
};

struct PhaseActivitySummary {
    double wakeAll = 1.0;
    double wakeRising = 1.0;
    double wakeFalling = 0.0;
    double wakeMaxRising = 1.0;
    std::uint32_t risingHits = 0;
    std::uint32_t risingDenom = 0;
    std::uint32_t fallingHits = 0;
    std::uint32_t fallingDenom = 0;
};

struct PortableScenarioStats {
    std::size_t scenarioCount = 0;
    std::size_t risingCandidates = 0;
    std::size_t workloadsCovered = 0;
    std::size_t opsModeled = 0;
    std::size_t opsUnmodeled = 0;
    double meanTotalTicks = 0.0;
};

struct ActivationCostEstimate {
    double expectedTicks = 0.0;
    double expectedWordMerges = 0.0;
    double expectedAtomicRmw = 0.0;
    std::uint32_t physicalWords = 0;
    std::uint32_t physicalLines = 0;
    std::uint32_t remoteCcdCount = 0;
};

// Physical publication site descriptor (P1.03/P1.04: replaces crude fanout/8 & fixed 0.65 novelty).
struct PhysicalActivationSite {
    std::uint32_t distinctLines = 0;
    std::uint32_t localWords = 0;
    std::uint32_t intraCcdWords = 0;
    std::uint32_t crossCcdWords = 0;
    std::uint32_t remoteCcdCount = 0;
    std::uint32_t concurrentWritersOnLine = 1;
    // Scenario-conditioned probability the target bit is already set (read-before-RMW skip).
    // Negative => use conservative derived default.
    double existingBitProb = -1.0;
};

struct ConditionalProbResult {
    double probability = 0.0;
    double weightedNumerator = 0.0;
    double weightedDenominator = 0.0;
    std::uint32_t hits = 0;
    std::uint32_t eligible = 0;
    cost::CostFidelity fidelity = cost::CostFidelity::Unknown;
    bool valid = false;
};

struct BranchPredictStats {
    double trueProb = 0.0;
    double transitionProb = 0.0;
    double mispredictRate2Bit = 0.0;
    double expectedMispredictTicks = 0.0;
    std::uint32_t executedSamples = 0;
    std::uint32_t mispredicts = 0;
    cost::CostFidelity fidelity = cost::CostFidelity::Unknown;
    bool valid = false;
};

struct NodeDurationStats {
    double meanTicks = 0.0;
    double varianceTicks = 0.0;
    double bodyTicks = 0.0;
    double dispatchTicks = 0.0;
    double activationTicks = 0.0;
    cost::CostFidelity fidelity = cost::CostFidelity::Derived;
};

struct BoolDiffOptions {
    std::vector<WeightedTraceSpec> traces;
    std::size_t sketchPhases = 1024;    // Max train phases per trace (0 = all train blocks).
    std::size_t threads = 0;            // Worker threads (0 = auto, up to 16).
    double coldFloor = 0.02;            // eta_cold in W_bal = max(W_eff, eta_cold * W_static).
    double dispatchCost = 4.0;          // Base per-supernode dispatch cost in W_eff.
    double robustBlendWeight = 0.8;     // p_rob = alpha * p_blend + (1 - alpha) * p_max.
    double stateMarginalWeight = 0.7;   // Blend between 4096-phase marginal and sketch state toggle.
    bool includeValidationBlocks = false;
    GuideUse guideUse = GuideUse::PlacementOnly;
    TargetTopology targetTopology{};
    std::size_t portableScenarios = 0;  // If > 0 (e.g. 96), extract correlated scenarios directly in memory.
};

struct NodeActivitySummary {
    double wakeBlend = 1.0;
    double wakeMax = 1.0;
    double wakeRobust = 1.0;
    double expectedCost = 1.0;
    std::uint64_t balancedWeight = 1;
};

struct RdtscLoadStats {
    std::size_t entriesParsed = 0;
    std::size_t stateMatches = 0;
    std::size_t readStateMatches = 0;
    std::size_t dpiMatches = 0;
    std::size_t valueMatches = 0;
    std::size_t opsWeighted = 0;
    double totalTicks = 0.0;
    double modelToTickScale = 1.0;
};

struct ScenarioLoadStats {
    std::size_t scenarioCount = 0;
    std::size_t entriesParsed = 0;
    std::size_t stateMatches = 0;
    std::size_t readStateMatches = 0;
    std::size_t dpiMatches = 0;
    std::size_t valueMatches = 0;
    std::size_t opsWeighted = 0;
    double meanTotalTicks = 0.0;
};

struct DagLevelSummary {
    std::vector<std::uint64_t> tLevel; // Longest path from any source (exclusive of node weight).
    std::vector<std::uint64_t> bLevel; // Longest path to any sink (inclusive of node weight; priority key).
    std::uint64_t criticalPathCost = 0;
    std::uint64_t totalCost = 0;
    std::vector<std::uint32_t> criticalPathNodes;
};

struct HotSupernode {
    std::uint32_t nodeIndex = 0;
    std::uint64_t staticCost = 0;
    double wakeBlend = 1.0;
    double wakeRobust = 1.0;
    double expectedCost = 0.0;
    double falseWakeupRate = 0.0;
};

struct GuardScore {
    core::ValueId signal;
    double trueProb = 1.0;
    double toggleProb = 1.0;
    double estimatedSaving = 0.0;
    std::uint32_t muxUses = 0;
    std::uint32_t writeUses = 0;
};

struct ClusterEvents {
    std::span<const partition::Event> domains;
    std::span<const std::uint32_t> byComputeUnit;
};

struct NodeWorkloadActivity {
    std::array<double, 4> perWorkload{};
    std::uint32_t workloadCount = 0;
    double minWorkload = 1.0;
    double blend = 1.0;
};

// Phase-7 P7A.1: Flat O(1) K-scenario & 4D-workload table for Hierarchical RepCut outer
// CCD partitioning & Closures::refine() minimizing E[max_c T_c(t)] (Astra §8 Risk 1).
struct RepCutScenarioTable {
    static constexpr std::size_t kMaxScenarios = 128;
    static constexpr std::size_t kWords = 2;

    struct Metrics {
        double expectedMakespan = 0.0;       // E[max_c T_c(t)] across K correlated scenarios
        double maxMeanIsland = 0.0;          // max_c E[T_c(t)]
        double stragglerAmplification = 1.0; // expectedMakespan / maxMeanIsland (target <= 1.20)
        std::array<double, 4> workloadMaxOverMean{1.0, 1.0, 1.0, 1.0}; // target <= 1.15
        std::array<double, 4> workloadMaxTicks{};
    };

    std::size_t numOps = 0;
    std::size_t numWorkloads = 1;
    std::size_t numScenarios = 0;
    std::array<double, 4> workloadWeights{1.0, 0.0, 0.0, 0.0};
    std::vector<std::uint8_t> scenarioWorkload; // [numScenarios]
    std::vector<double> scenarioWeight;         // [numScenarios], sums to 1.0

    // Flat per-op arrays indexed by i in [0, numOps):
    std::vector<float> opLiveBlend;             // [numOps] P6A/P8A blended live body ticks
    std::vector<float> opWorkloadTicks;         // [numOps * 4] per-workload live body ticks
    std::vector<float> opActiveTicks;           // [numOps] calibrated Zen-4 body ticks when active
    std::vector<float> stateWorkTicks;         // Optional mean residual per state writer, independent of activity
    std::vector<std::uint64_t> opScenarioBits;  // [numOps * 2] active bitmask across [0, numScenarios)

    // Phase-8 P8A-2: Sparse auxiliary execution-region terms (notification scatter, companion, dispatch).
    std::vector<RepCutCostTerm> auxiliaryTerms;
    std::vector<std::uint32_t> termOffsets;           // [numOps + 1] CSR into auxiliaryTerms (empty if none)
    std::vector<std::uint64_t> auxiliaryScenarioBits; // [auxCount * 2]
    std::vector<float> auxiliaryWorkloadTicks;        // [auxCount * 4]

    // Authoritative single-source-of-truth live cost (calibrated body + auxiliary terms) for unit i.
    double estimatedLiveCost(std::size_t unit) const noexcept;

    // Incremental O(popcount) update when opIdx enters/leaves island c in Closures::update().
    void updateIsland(std::size_t opIdx, std::size_t island, bool add,
                      std::span<double> islandScenarioTicks,
                      std::span<double> islandWorkloadTicks) const noexcept;

    Metrics evaluateIslands(std::size_t numIslands,
                            std::span<const double> islandScenarioTicks,
                            std::span<const double> islandWorkloadTicks) const noexcept;
};

// Phase-7 P7A.2: Bulk clone descriptor for fast O(1)-amortized guide inheritance (1M+ clones < 0.3s).
struct ClonedOpRecord {
    core::OperationId original;
    core::OperationId clone;
    core::ValueId originalResult;
    core::ValueId cloneResult;
};

// Phase-7 P7A.3: Physical cache-line coherence traffic descriptor & report (Astra §6.4 / §8 Risk 2).
struct ExportedStateTrafficDesc {
    core::OperationId stateDecl{};
    std::uint32_t ownerLane = 0;        // global lane in [0, numIslands * lanesPerIsland)
    std::uint32_t ownerIsland = 0;      // owning CCD in [0, numIslands)
    std::uint32_t byteSize = 1;         // scalar byte size (or single-element size for arrays)
    std::uint64_t readerIslandMask = 0; // bitmask of islands reading this state
    bool isArray = false;               // true => sparse write-port log (not packed into scalar CLs)
    double overrideToggleRate = -1.0;   // <0 => query model.stateToggleRatePerCycle(stateDecl)
};

struct RepCutCoherenceReport {
    std::size_t exportedScalars = 0;
    std::size_t exportedArrays = 0;
    std::size_t scalarCacheLines = 0;
    double expectedChangedScalars = 0.0;
    double expectedChangedLogicalBytes = 0.0;
    double expectedDirtyScalarLines = 0.0;
    double expectedRemoteClTransfers = 0.0; // N_remoteCL = sum_l p_dirty(l) * d_rem(l)
    double naiveScatteredRemoteCl = 0.0;    // baseline if every changed scalar touches a distinct CL
    double estimatedCommitPullTicks = 0.0;  // worst-lane Zen-4 commit + pull + remote CL ticks/cyc
    std::vector<std::uint32_t> optimalOrder; // sorted by (ownerLane, readerIslandMask, -toggleRate)
};

class Model {
public:
    bool hasRdtscWeights() const noexcept;
    double rdtscTicks(core::OperationId operation) const noexcept;

    // Wave 5.0/5.1: extract K correlated rising-edge scenarios directly from canonical
    // foldedNeed() bit-planes paired with pure local Zen-4 body costs (zero external TSV!).
    PortableScenarioStats buildPortableScenarios(std::size_t count = 96,
                                                 const TargetTopology* topology = nullptr);
    PortableScenarioStats refreshPortableScenarios();
    bool hasPortableScenarios() const noexcept;
    bool portableScenariosStale() const noexcept;
    const cost::CostEpoch& costEpoch() const noexcept;
    const TargetTopology& targetTopology() const noexcept;
    void setTargetTopology(const TargetTopology& topology);
    const cost::HwCostPriors& hwPriors() const noexcept;
    void setHwPriors(const cost::HwCostPriors& priors);

    std::size_t scenarioCount() const noexcept;
    std::span<const std::string> scenarioWorkloads() const noexcept;
    std::span<const double> scenarioWorkloadWeights() const noexcept;
    // Pure local execution-region scenario weights (invariant across 8T vs 64T: localBody8 == localBody64!).
    // Topology differences enter strictly via evaluatePhysicalEdgeLatency / estimatePhysicalActivationCost.
    std::size_t nodeScenarioWeights(std::uint64_t staticCost,
                                    std::span<const core::OperationId> members,
                                    std::span<std::uint64_t> out,
                                    cost::ExecutionMode mode = cost::ExecutionMode::EventDriven) const noexcept;

    // Canonical L1 folded demand & fidelity (P0.17, P1.05):
    // Priority: final schedule eventNeeds_ -> boolDiffOpFolded -> raw needed -> empty.
    BitView foldedNeed(core::OperationId operation) const noexcept;
    // Phase-6 P6A-m6b: Collect rising-edge-aligned activity bitset for a supernode
    // (carrying pre-fold !opIsEventOp falling-edge updates forward onto risingPhaseWords
    // and packing rising-only cycles for exact Mode::Fast 2-bit BPU replay).
    std::size_t collectRisingActivityWords(std::span<const core::OperationId> members,
                                           std::vector<std::uint64_t>& scratch,
                                           std::span<const std::uint64_t>& outView) const;
    cost::CostFidelity operationFidelity(core::OperationId operation) const noexcept;

    // Phase-conditional activity masks (P0.13: separate rising, falling & exceptional transitions).
    BitView validTransitionMask() const noexcept;
    BitView risingPhaseMask() const noexcept;
    BitView fallingPhaseMask() const noexcept;
    BitView exceptionalPhaseMask() const noexcept;
    bool isOperationModeled(core::OperationId operation) const noexcept;
    double zen4OpBodyTicks(core::OperationId operation) const noexcept;
    PhaseActivitySummary phaseConditionalSummary(std::span<const core::OperationId> members) const noexcept;
    double conditionalWakeProb(std::span<const core::OperationId> members, BitView eligibleMask) const noexcept;
    double valueToggleProbOnMask(core::ValueId value, BitView eligibleMask) const noexcept;
    double stateChangeProbOnMask(core::OperationId stateDecl, BitView eligibleMask) const noexcept;

    // L2 Physical Hardware Evaluators (GrhPhysicalCost01 contract.hpp):
    double evaluatePhysicalEdgeLatency(cost::DistanceClass dist, std::uint32_t distinctLines,
                                       bool needsSync = true) const noexcept;
    double evaluateSameLineRemoteNotify(std::uint32_t hitCount) const noexcept;
    double evaluateCoherenceReacquireProb(double writeRate, double readRate) const noexcept;
    double evaluateWriterBounceDelta(std::uint32_t writersInFromCcd, std::uint32_t writersInToCcd,
                                     std::uint32_t totalWriters) const noexcept;
    ActivationCostEstimate estimatePhysicalActivationCost(double changeProb,
                                                          const PhysicalActivationSite& site) const noexcept;
    ActivationCostEstimate estimateActivationCost(double changeProb, std::uint32_t fanoutReaders,
                                                  std::uint32_t remoteCcds = 0) const noexcept;
    NodeDurationStats predictedNodeDurationStats(std::uint64_t staticCost,
                                                 std::span<const core::OperationId> members,
                                                 cost::ExecutionMode mode = cost::ExecutionMode::EventDriven) const noexcept;

    // Bit-parallel chronological 2-bit saturating branch predictor & conditional probabilities (§3.8, §5.8):
    ConditionalProbResult trueProbGiven(core::ValueId condition, BitView executedMask) const noexcept;
    ConditionalProbResult trueProbGiven(core::ValueId condition,
                                        std::span<const core::OperationId> regionMembers) const noexcept;
    double transitionProbGiven(core::ValueId condition, BitView executedMask) const noexcept;
    double mispredictRate2Bit(core::ValueId condition, BitView executedMask) const noexcept;
    BranchPredictStats evaluateBranch(core::ValueId condition, BitView executedMask) const noexcept;
    BranchPredictStats evaluateBranch(core::ValueId condition,
                                      std::span<const core::OperationId> regionMembers) const noexcept;

    ModelSource source() const noexcept;
    GuideUse guideUse() const noexcept;
    void setGuideUse(GuideUse use);
    bool placementOnly() const noexcept;
    // Returns an empty model when placementOnly() is true so structural B3 packing
    // stays decoupled from placement/scheduling activity weights.
    Model forStructuralPacking() const noexcept;
    bool supportsCloneInheritance() const noexcept;
    std::size_t workloadCount() const noexcept;
    std::array<double, 4> workloadWeights() const noexcept;
    NodeWorkloadActivity nodeWorkloadActivity(std::span<const core::OperationId> members) const noexcept;
    std::array<double, 4> nodeWorkloadMeanTicks(
        std::uint64_t staticCost, std::span<const core::OperationId> members,
        cost::ExecutionMode mode = cost::ExecutionMode::EventDriven) const noexcept;

    std::size_t sampleCount() const noexcept;
    BitView chg(core::ValueId value) const noexcept;
    BitView need(core::OperationId operation) const noexcept;
    BitView tru(core::ValueId condition) const noexcept;
    std::size_t size(core::OperationId operation) const noexcept;
    std::size_t size(core::OperationKind kind, std::size_t width) const noexcept;

    double executionFrequency(core::OperationId operation) const noexcept;
    double mergedWakeFrequency(core::OperationId lhs, core::OperationId rhs) const noexcept;
    std::size_t companionCycles(core::OperationId wake, core::OperationId companion) const noexcept;
    double guardedExecutionFrequency(core::OperationId operation, core::ValueId condition) const noexcept;

    // Calibrated O(1) scalar activity queries (profitability-only; never a legality proof).
    bool hasValueRecord(core::ValueId value) const noexcept;
    bool hasOperationRecord(core::OperationId operation) const noexcept;
    bool isConstantValue(core::ValueId value) const noexcept;
    double toggleProb(core::ValueId value) const noexcept;
    double maxToggleProb(core::ValueId value) const noexcept;
    double robustToggleProb(core::ValueId value) const noexcept;
    double trueProb(core::ValueId value) const noexcept;
    double wakeProb(core::OperationId operation) const noexcept;
    double maxWakeProb(core::OperationId operation) const noexcept;
    double falseWakeupProb(core::OperationId operation) const noexcept;
    double falseWakeupRate(core::OperationId operation) const noexcept;
    double expectedOpCost(core::OperationId operation) const noexcept;
    double stateChangeProb(core::OperationId stateDecl) const noexcept;

    // Phase-7 P7A.1: Exact single-op P6A rising-carry live ticks, per-cycle state toggle rate,
    // and flat K-scenario burst-straggler table for Hierarchical RepCut outer partitioning.
    double opLiveTicks(core::OperationId operation) const noexcept;
    std::array<double, 4> opWorkloadLiveTicks(core::OperationId operation) const noexcept;
    double stateToggleRatePerCycle(core::OperationId stateDecl) const noexcept;
    RepCutScenarioTable buildRepCutScenarioTable(std::span<const core::OperationId> ops,
                                                 std::size_t maxScenarios = 96) const;

    bool hasSiliconCalibration() const noexcept;
    double calibratedBodyTicks(core::OperationId operation) const noexcept;
    double calibrationConfidence(core::OperationId operation) const noexcept;
    const CalibratedPhysicalPriors& calibratedPhysicalPriors() const noexcept;
    RepCutScenarioTable buildRepCutScenarioTable(const core::Graph& graph,
                                                 std::span<const core::OperationId> ops,
                                                 const RepCutCostOptions& options) const;
    bool supportsJointActivityCover() const noexcept;
    JointActivityWorkspace makeJointActivityWorkspace(const JointCoverOptions& options = {}) const;

    // Exact bit-parallel supernode wake probabilities and unified calibrated KM1 weights.
    double supernodeWakeProb(std::span<const core::OperationId> members) const noexcept;
    double supernodeMaxWakeProb(std::span<const core::OperationId> members) const noexcept;
    double supernodeRobustWakeProb(std::span<const core::OperationId> members) const noexcept;
    double expectedNodeCost(std::uint64_t staticCost, std::span<const core::OperationId> members) const noexcept;
    NodeActivitySummary summarizeNode(std::uint64_t staticCost, std::span<const core::OperationId> members,
                                      double coldFloor = -1.0) const noexcept;
    std::uint64_t calibratedNodeWeight(std::uint64_t staticCost, std::span<const core::OperationId> members,
                                       double coldFloor = -1.0) const noexcept;
    std::uint64_t calibratedBoundaryWeight(core::ValueId boundaryValue, std::size_t fanout = 0,
                                           bool applyFanoutFactor = true) const noexcept;
    std::uint64_t calibratedStateWeight(core::OperationId stateDecl) const noexcept;

    // Fast O(1) batch & hot-cone queries for synthesis and program-synthesis passes.
    void batchTrueProb(std::span<const core::ValueId> values, std::span<double> out) const noexcept;
    void batchToggleProb(std::span<const core::ValueId> values, std::span<double> out) const noexcept;
    std::vector<GuardScore> batchOdcGuardScores(const core::Graph& graph,
                                                std::span<const core::ValueId> signals) const;
    std::vector<HotSupernode> rankHotSupernodes(std::span<const std::uint64_t> staticCosts,
                                                std::span<const std::uint32_t> memberOffsets,
                                                std::span<const core::OperationId> memberOps,
                                                std::size_t limit = 200) const;

    // ODC controlling-signal profitability scoring (for synthesis rewrites).
    GuardScore odcGuardScore(const core::Graph& graph, core::ValueId signal) const noexcept;
    std::vector<GuardScore> rankOdcGuards(const core::Graph& graph, std::size_t limit = 100,
                                          double maxMinorityProb = 0.05) const;

private:
    friend struct GuideModelFixture;
    // The files must originate from this exact simplified graph. Record keys
    // are dense serialization ordinals and are mapped back to live IDs.
    static Model load(const core::Graph& graph, const std::filesystem::path& samplePrefix);

    // Build a calibrated short-trace Boolean-difference activity model from one
    // or more weighted Evolution observations.
    static Model buildBoolDiff(const core::Graph& graph, const BoolDiffOptions& options);

    // Load measured Zen-4 RDTSC per-symbol weights (TSV: kind\tkey\tticks) into
    // this model so calibratedNodeWeight() / summarizeNode() reflect real measured ticks.
    RdtscLoadStats loadRdtscWeights(const core::Graph& graph, const std::filesystem::path& path,
                                    double blend = 0.85, bool allowCrossTopology = false);
    // Load multi-scenario Zen-4 RDTSC duration vectors (TSV: #scenarios K wl_0 ... wl_{K-1},
    // rows kind\tkey\tt_0,...,t_{K-1}) for Wave 4 scenario-aware scheduling & weighted-CP NBA.
    ScenarioLoadStats loadScenarioWeights(const core::Graph& graph, const std::filesystem::path& path,
                                          double blend = 0.85, bool allowCrossTopology = false);
    SiliconCalibrationStats loadSiliconCalibration(const core::Graph& graph,
                                                   const std::filesystem::path& calibrationPath,
                                                   const SiliconCalibrationOptions& options = {});

    struct Data;
    struct EventNeeds;
    friend class JointActivityWorkspace;
    std::pair<double, double> supernodeWakeProbs(std::span<const core::OperationId> members) const noexcept;
    friend Model buildPredefinedModel(const core::Graph& graph);
    friend Model buildBoolDiffModel(const core::Graph& graph, const BoolDiffOptions& options);
    friend void foldEventNeeds(Model&, const core::Graph&, const partition::EventAnalysis&,
                               std::span<const core::OperationId>, ClusterEvents);
    friend void inheritClonedRecords(Model& model, core::OperationId original, core::OperationId clone,
                                     core::ValueId originalResult, core::ValueId cloneResult);
    friend void reserveClones(Model& model, std::size_t expectedNewOps, std::size_t expectedNewValues,
                              std::size_t maxOpIndex, std::size_t maxValueIndex);
    friend void inheritClonedRecordsBatch(Model& model, std::span<const ClonedOpRecord> records);
    friend void invalidateEventNeeds(Model& model) noexcept;
    std::shared_ptr<Data> data_;
    std::shared_ptr<EventNeeds> eventNeeds_;
};

// Fold raw activity independently in each sample window using the canonical Z1 events.
// Other Model copies retain their own need views.
void foldEventNeeds(Model& model, const core::Graph& graph, const partition::EventAnalysis& events,
                    std::span<const core::OperationId> compute, ClusterEvents clusters = {});

// The records of a pure single-result clone are identical to those of its original.
void inheritClonedRecords(Model& model, core::OperationId original, core::OperationId clone,
                          core::ValueId originalResult, core::ValueId cloneResult);

// Phase-7 P7A.2: Pre-allocate internal Model tables and batch-inherit 1M+ RepCut clones in O(N).
void reserveClones(Model& model, std::size_t expectedNewOps, std::size_t expectedNewValues,
                   std::size_t maxOpIndex = 0, std::size_t maxValueIndex = 0);
void inheritClonedRecordsBatch(Model& model, std::span<const ClonedOpRecord> records);

// Phase-7 P7A.3: Estimate physical cross-CCD cache-line coherence traffic (Astra §6.4 N_remoteCL)
// and produce a hotness+reader-mask-packed layout order for exported scalars.
RepCutCoherenceReport estimateRepCutCoherenceTraffic(const Model& model,
                                                     std::span<const ExportedStateTrafficDesc> exports,
                                                     std::uint32_t numIslands,
                                                     std::uint32_t lanesPerIsland = 8);

// Drop cached folded event needs (e.g. before refolding after cross-domain cloning).
void invalidateEventNeeds(Model& model) noexcept;

// Compute exact latency-aware tLevel/bLevel critical-path priorities over a CSR DAG.
// edgeLatencies may be empty (zero latency) or match edgeTargets.size().
DagLevelSummary computeDynamicLevels(std::span<const std::uint64_t> nodeWeights,
                                     std::span<const std::uint32_t> edgeOffsets,
                                     std::span<const std::uint32_t> edgeTargets,
                                     std::span<const std::uint64_t> edgeLatencies = {});

std::string modelSessionKey(const core::Graph& graph);
std::unique_ptr<core::Pass> makeGuideModelPass(std::span<const std::string_view> arguments,
                                               std::string& error);

} // namespace wolvrix::lib::transform::guide

#endif
