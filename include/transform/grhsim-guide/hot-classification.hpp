#ifndef WOLVRIX_TRANSFORM_GRHSIM_GUIDE_HOT_CLASSIFICATION_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_GUIDE_HOT_CLASSIFICATION_HPP

#include "transform/grhsim-cost/contract.hpp"
#include "transform/grhsim-guide/model.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace wolvrix::lib::transform::guide {

// Wave 5.2 / Phase 2 Verified 3-Label s-t Min-Cut Direct-Hot & Push/Pull Classifier.
//
// Ordered execution labels per candidate node v:
//   (h_v = 0, z_v = 0) -> cost::ExecutionMode::EventDriven    (0)
//   (h_v = 1, z_v = 0) -> cost::ExecutionMode::GuardedGroup   (1)
//   (h_v = 1, z_v = 1) -> cost::ExecutionMode::DirectFastPure (2)
// Enforces z_v <= h_v via infinite-capacity arc z_v -> h_v.
//
// Jointly optimizes:
//   - Per-node unary costs C_v(0), C_v(1), C_v(2) (+ optional code-size deltas)
//   - Removable shared publication/comparison features w_g * (1 - prod_{v in R_g} z_v)
//   - Shared guarded-group setup costs c_G * [exists v in G : h_v = 1]
//   - Submodular Push vs PullGeneration delivery groups (s_e = 1 Push, s_e = 0 Pull)
//   - Structural producer->consumer implication constraints (z_v -> z_u)
//   - Optional outer Lagrangian multiplier eta >= 0 enforcing a code-size budget.

struct HotCandidateNode {
    std::uint32_t id = 0;
    double costEventDriven = 0.0;   // C_v(0)
    double costGuardedGroup = 0.0;  // C_v(1)
    double costDirectFast = 0.0;    // C_v(2)
    double codeBytesGuarded = 0.0;  // Extra .text bytes for GuardedGroup vs EventDriven
    double codeBytesDirect = 0.0;   // Extra .text bytes for DirectFastPure vs EventDriven
    bool allowGuarded = true;
    bool allowDirect = true;
    bool forceDirect = false;
};

struct HotSharedFeature {
    // Eliminated iff ALL requiredConsumers are promoted (z_v=1 if requireDirect, else h_v=1).
    double savingTicks = 0.0;
    std::vector<std::uint32_t> requiredConsumers;
    bool requireDirect = true;
    double codeByteSaving = 0.0; // .text bytes saved when all requiredConsumers are promoted
};

struct HotGuardedGroup {
    // Charged once if ANY member has h_v = 1 (GuardedGroup or DirectFastPure).
    double setupCostTicks = 0.0;
    std::vector<std::uint32_t> members;
};

struct HotDeliveryGroup {
    // Push cost = pushFixed + sum_i pushPerCold[i] * (1 - z_i)
    // Pull cost = pullFixed + sum_i pullPerCold[i] * (1 - z_i)
    // Submodular whenever (pushPerCold[i] - pullPerCold[i]) has uniform sign across all i.
    std::uint32_t id = 0;
    double pushFixedTicks = 0.0;
    double pullFixedTicks = 0.0;
    std::vector<std::uint32_t> consumers;
    std::vector<double> pushPerColdTicks;
    std::vector<double> pullPerColdTicks;
    bool allowPull = true;
    double codeBytesPull = 0.0; // Extra .text bytes for Pull vs Push
};

struct HotImplication {
    // Structural implication: z_{dependent} <= z_{prerequisite} (arc dependent -> prerequisite).
    std::uint32_t dependent = 0;
    std::uint32_t prerequisite = 0;
};

struct HotClassificationProblem {
    std::vector<HotCandidateNode> nodes;
    std::vector<HotSharedFeature> sharedFeatures;
    std::vector<HotGuardedGroup> guardedGroups;
    std::vector<HotDeliveryGroup> deliveryGroups;
    std::vector<HotImplication> implications;
    // Fixed-point integer scaling factor for Dinic's exact max-flow (default 1000 = 0.001 tick precision).
    double capacityScale = 1000.0;
};

struct HotClassificationSolution {
    std::vector<cost::ExecutionMode> nodeModes;
    std::vector<cost::DeliveryKind> deliveryModes;
    double totalEnergyTicks = 0.0;
    double baselineEventTicks = 0.0;
    double savedTicks = 0.0;
    double extraCodeBytes = 0.0;
    double lagrangianEta = 0.0;
    std::uint32_t directCount = 0;
    std::uint32_t guardedCount = 0;
    std::uint32_t eventCount = 0;
    std::uint32_t pullCount = 0;
    std::uint32_t nonSubmodularGroupsFixed = 0;
};

// Solve the exact 3-label s-t min-cut problem at a fixed code-size multiplier eta >= 0.
HotClassificationSolution solveHotClassification(const HotClassificationProblem& problem,
                                                 double codeBudgetEta = 0.0);

// Solve with an outer Lagrangian bisection on eta >= 0 to satisfy extraCodeBytes <= maxExtraCodeBytes.
HotClassificationSolution solveHotClassificationWithBudget(const HotClassificationProblem& problem,
                                                           double maxExtraCodeBytes,
                                                           std::uint32_t maxIterations = 24);

// Build a HotClassificationProblem directly from a calibrated guide::Model & supernode schedule view.
// Guide-only POD contract (zero dependency on grhsim-emit / grhsim-partition) for Phase-3 Joint Spec #1.
using HotId = std::uint32_t;
inline constexpr HotId kNoHotId = UINT32_MAX;

struct HotRange {
    HotId begin = 0;
    HotId count = 0;
};

enum class HotPushTier : std::uint8_t {
    SameTask = 0,
    IntraCcdOrdered = 1,
    CrossCcdPlane = 2,
    CrossCcdAtomic = 3,
};

enum HotSemanticFlags : std::uint32_t {
    kHotFlagNone            = 0u,
    kHotPureD1D5            = 1u << 0, // Passes D1-D5 purity checks
    kHotDominantOnlyGate    = 1u << 1, // Single canonical dominant detector (D0)
    kHotPlainStoreEligible  = 1u << 2, // !eventResample && !notifyOutput && !observed && !countChange && !backward
    kHotHasStickyOrFilter   = 1u << 3, // Has stickyEnable or bit/leaf filter
    kHotInIndivisibleHelper = 1u << 4, // Member of an indivisible compute_shared_bytes_* run
    kHotHasInternalReactiv  = 1u << 5, // Self/internal reactivation (forbids G4 grouping)
};

struct HotPlanBuildOptions {
    std::uint32_t workerThreads = 1;
    std::uint32_t cacheGroups = 1;
    bool enableDirect = true;
    bool enableGuardedGroups = true;
    bool enablePull = true;
    bool preserveSharedHelpers = true;
    // Phase-7 P7A.3: When true, classifies an autonomous 1x8 Hierarchical RepCut CCD island
    // (0 cross-CCD comb boundaries => PullGeneration disabled & private-L3 8T DirectFastPure floor).
    bool hierarchicalIsland = false;
    std::uint32_t maxGuardedMembers = 8;
    std::uint32_t maxPublicationPlanes = 2;
    std::int64_t maxExtraCodeBytes = 0;
    double minExpectedSavingTicks = 0.0;
    std::uint64_t topologyFingerprint = 0;
    std::uint32_t schemaVersion = 1;

    // Phase-4 calibrated DirectFastPure & feedback controls (calibrated to M3 #294 +6.5% 64T win):
    // - minDirectActProb: optional per-workload min-activity floor (default 0.0 per #295 to preserve +6.5% 64T Dinic win).
    // - tageBranchDamp: gentle Zen-4 TAGE damping factor applied to 2-bit counter mispredict rate.
    // - minPlainStoreRemoteToggle: preserve silent-store guard on ultra-cold cross-CCD boundaries below this toggleProb.
    // - feedbackDampingAlpha: damping alpha in [0, 1] for joint alternating feedback weights.
    double minDirectActProb = 0.0;
    double tageBranchDamp = 0.85;
    double minPlainStoreRemoteToggle = 0.20;
    double feedbackDampingAlpha = 0.60;
};

struct ModelHotNodeDesc {
    std::uint64_t staticCost = 1;
    std::span<const core::OperationId> members;
    std::uint32_t fanoutReaders = 0;
    std::uint32_t remoteCcds = 0;
    bool pureCombinational = true;
    bool hasExternalEffect = false;
    bool singleEventDomain = true;

    // Phase-3 physical layout & legality metadata (defaults keep legacy callers compatible).
    HotId taskId = kNoHotId;
    HotId taskByteId = kNoHotId;
    HotId slotIndex = kNoHotId;
    HotId notifySignatureId = kNoHotId; // Structurally interned Notify(a, u) == Notify(a, v) ID
    HotId helperRunId = kNoHotId;       // Indivisible shared-helper run ID
    std::uint32_t semanticFlags = kHotFlagNone;
};

struct ModelHotEdgeDesc {
    std::uint32_t producerNode = 0;
    std::vector<std::uint32_t> consumerNodes;
    core::ValueId boundaryValue{};
    std::uint32_t remoteCcds = 0;
    bool allowPull = true;

    // Phase-3 physical routing & reachability metadata (empty vectors fall back to legacy pricing).
    HotId producerTaskId = kNoHotId;
    HotId producerCcdId = kNoHotId;
    std::vector<HotId> consumerTaskIds;
    std::vector<HotId> consumerCcdIds;
    std::vector<HotPushTier> consumerPushTiers;
    std::vector<std::uint8_t> consumerFastReachable; // 1 iff pTask < cTask && fastReachability.reaches(pTask, cTask)
    bool fallbackTable = false;
    bool plainStoreEligible = true;
    std::uint32_t semanticFlags = kHotFlagNone;
};

struct HotClassificationMapping {
    std::vector<HotId> nodeToUnit;              // schedule node -> contracted Dinic unit
    std::vector<HotRange> unitMembers;          // unit -> slice into memberNodeIds
    std::vector<HotId> memberNodeIds;           // original schedule node IDs ordered by slot
    std::vector<HotId> unitLeader;              // leader schedule node ID (lowest slot in unit)
    std::vector<HotId> unitTaskId;              // owning MTask ID per unit
    std::vector<HotId> unitByteId;              // physical TaskByte ID per unit
    std::vector<HotId> edgeToDeliveryGroup;     // input edge index -> HotDeliveryGroup index (or kNoHotId)
    std::vector<HotRange> edgePullRanges;       // input edge index -> slice of edgePullConsumerNodes
    std::vector<HotId> edgePullConsumerNodes;   // exact schedule consumer node IDs covered by Pull if Pull selected
    std::vector<HotId> boundaryToSharedFeature; // input edge index -> plainStore HotSharedFeature index (or kNoHotId)
    std::vector<HotRange> helperMembers;        // indivisible helper runs -> slice of helperNodeIds
    std::vector<HotId> helperNodeIds;
    std::uint64_t topologyFingerprint = 0;
    std::uint64_t costModelFingerprint = 0;
    std::uint32_t schemaVersion = 1;

    // Expand unit-level Dinic solution back to per-schedule-node ExecutionModes.
    std::vector<cost::ExecutionMode> expandNodeModes(const HotClassificationSolution& solution) const;
};

struct HotClassificationBuildResult {
    HotClassificationProblem problem;
    HotClassificationMapping mapping;
};

HotClassificationBuildResult buildHotClassificationProblem(const Model& model,
                                                           std::span<const ModelHotNodeDesc> nodes,
                                                           std::span<const ModelHotEdgeDesc> edges,
                                                           const HotPlanBuildOptions& options);

HotClassificationProblem buildHotClassificationProblem(const Model& model,
                                                       std::span<const ModelHotNodeDesc> nodes,
                                                       std::span<const ModelHotEdgeDesc> edges);

// Phase-4 Joint Activity-Partition-Slot Co-Optimization POD Feedback Contract (grhsim-guide -> grhsim-partition).
enum class HotNetKind : std::uint8_t {
    Payload = 0,        // Retained for Direct, Push, and Pull (grh_storage_ payload read traffic)
    PushActivation = 1, // Live non-Direct consumers only (deleted if plainStore)
    PullLine = 2,       // Charged once per physical 64B producer PullLine
};

enum HotFeedbackNodeFlags : std::uint8_t {
    kHotFbNone           = 0u,
    kHotFbGuardLeader    = 1u << 0,
    kHotFbGuardEligible  = 1u << 1,
    kHotFbDirectLegal    = 1u << 2,
    kHotFbHighConfidence = 1u << 3,
};

struct HotNodeFeedback {
    double modeMeanTicks = 0.0;                 // Mode-conditioned weighted expected work bar{D}_v
    std::array<double, 4> workloadMeanTicks{};  // Per-workload linear means [CoreMark, MicroBench, Linux50k, Other]
    float staticBytes = 0.0f;                   // Attributable static footprint S_v
    HotId notifySignatureId = kNoHotId;         // Structurally interned Notify(a, v) ID for G4 packing
    HotId guardGroupId = kNoHotId;              // Assigned G4 group ID (or kNoHotId)
    cost::ExecutionMode execMode = cost::ExecutionMode::EventDriven;
    std::uint8_t flags = kHotFbNone;
};

struct HotBoundaryFeedback {
    cost::DeliveryKind deliveryKind = cost::DeliveryKind::Push;
    std::uint8_t plainStore = 0;                // 1 iff ALL consumers DirectFastPure (zero activation net)
    double modeCutWeight = 0.0;                 // Damped prospective cross-CCD cut weight w_e(x, y)
    HotId physicalPullLineId = kNoHotId;        // Physical 64B PullLine ID when deliveryKind == PullGeneration
};

struct HotPhysicalNetFeedback {
    HotId producerNode = kNoHotId;
    HotRange pinRange{};                        // Slice into HotModeFeedback::netPins
    HotId physicalId = kNoHotId;                // Boundary ID (Payload/Push) or PullLine ID (PullLine)
    double crossCcdCost = 0.0;                  // Damped prospective cross-CCD connectivity weight
    HotNetKind kind = HotNetKind::Payload;
};

struct HotModeFeedback {
    std::uint32_t abiVersion = 1;
    std::uint32_t iteration = 0;                // 0 = Pass-0 seed, 1 = post-Dinic1, 2 = post-Dinic2
    std::uint32_t workloadCount = 0;            // Active workloads (<= 4)
    std::array<double, 4> workloadWeights{};
    std::vector<HotNodeFeedback> nodes;         // Indexed by schedule node ID
    std::vector<HotBoundaryFeedback> boundaries;// Indexed by schedule boundary ID
    std::vector<HotPhysicalNetFeedback> nets;   // Split physical nets (Payload + PushActivation + PullLine)
    std::vector<HotId> netPins;                 // Flattened pin arrays
    std::uint64_t topologyFingerprint = 0;
};

// Pass-0 cheap topology-neutral seed feedback (for initial mode-aware CCD placement & 4D balancing).
HotModeFeedback buildSeedHotFeedback(const Model& model,
                                     std::span<const ModelHotNodeDesc> nodes,
                                     std::span<const ModelHotEdgeDesc> edges,
                                     const HotPlanBuildOptions& options);

// Exact post-Dinic damped physical split-net & 4D workload-mean feedback for warm-start re-partitioning.
HotModeFeedback buildModeFeedback(const Model& model,
                                  std::span<const ModelHotNodeDesc> nodes,
                                  std::span<const ModelHotEdgeDesc> edges,
                                  const HotClassificationMapping& mapping,
                                  const HotClassificationSolution& solution,
                                  const HotPlanBuildOptions& options,
                                  const HotModeFeedback* prev = nullptr);

// Phase-4 2D Double Partitioning Outer-Layer CCD Cone Replication (RepCut) exact Dinic min-cut closure API.
// Caller constructs directed frontier graph (s -> local INF, fixed remote -> t INF, optional replica u -> t c_{u,g},
// reversed dependency b -> a or b -> q -> a capacity C_{ab,g}); sourceSide[v] == 1 indicates local availability/replica.
struct CcdRepCutArc {
    std::uint32_t from = 0;
    std::uint32_t to = 0;
    std::uint64_t capacity = 0;
};

struct CcdRepCutProblem {
    std::uint32_t vertexCount = 0;
    std::uint32_t arcCount = 0;
    std::uint32_t source = 0;
    std::uint32_t sink = 1;
    const CcdRepCutArc* arcs = nullptr;
};

struct CcdRepCutSolution {
    std::uint64_t cutCost = 0;
    std::uint8_t* sourceSide = nullptr; // caller-owned buffer of size [vertexCount]
};

[[nodiscard]] bool solveCcdRepCutClosure(const CcdRepCutProblem& problem,
                                         CcdRepCutSolution& solution);

} // namespace wolvrix::lib::transform::guide

#endif
