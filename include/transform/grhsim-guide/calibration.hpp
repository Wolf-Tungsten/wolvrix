#ifndef WOLVRIX_TRANSFORM_GRHSIM_GUIDE_CALIBRATION_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_GUIDE_CALIBRATION_HPP

#include "core/transform.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wolvrix::lib::transform::guide {

// Phase-8 P8A-1: Deterministic stable RTL-region hierarchy key (no design-specific hardcoding).
std::string extractStableRegionName(std::string_view symbolName, std::uint32_t depth = 4);
std::uint64_t computeStableRegionKey(std::string_view symbolName, std::uint32_t depth = 4) noexcept;

// Phase-8 P8A-1: Zero-runtime-overhead compile-time provenance sidecar (GrhCalMap01).
// Written alongside generated C++ after final contraction/placement/progsynth (never embedded in emulator binary).
struct CalMapHeader {
    std::uint32_t version = 1;
    std::uint32_t taskCount = 0;
    std::uint32_t regionCount = 0;
    std::uint32_t entryCount = 0;
    std::uint32_t featureCount = 0;

    std::uint64_t graphFingerprint = 0;
    std::uint64_t semanticFingerprint = 0;
    std::uint64_t scheduleFingerprint = 0;
    std::uint64_t compilerFingerprint = 0;
    std::uint64_t layoutFingerprint = 0;

    std::uint32_t islands = 1;
    std::uint32_t lanesPerIsland = 1;
    std::uint32_t physicalCcds = 1;
    std::uint32_t lanesPerPhysicalCcd = 1;
};

struct CalRegionDictEntry {
    std::uint64_t stableKey = 0;
    std::uint64_t parentKey = 0;
    std::string name;
};

struct CalTaskRow {
    std::uint32_t task = 0;
    std::uint32_t island = 0;
    std::uint32_t physicalCcd = 0;
    std::uint32_t homeLane = 0;
    std::uint32_t fixedHome = 0;
    std::uint32_t entryBegin = 0;
    std::uint32_t entryCount = 0;
    std::uint32_t featureBegin = 0;
    std::uint32_t featureCount = 0;
};

struct CalRegionEntry {
    std::uint32_t regionIdx = 0;
    std::uint32_t stateOrdinal = 0;
    float activeBodyTicks = 0.0f;
    float expectedBodyTicks = 0.0f;
};

enum class CalFeatureKind : std::uint16_t {
    DispatchChecks = 0,
    BranchMisses = 1,
    LocalNotifyRuns = 2,
    LocalNotifyLines = 3,
    AtomicRmws = 4,
    ScalarActivityMasks = 5,
    SharedHelperCalls = 6,
    FallbackTableCalls = 7,
    WideLimbOps = 8,
    StateReads = 9,
    StateWrites = 10,
    DpiCalls = 11
};

struct CalFeatureEntry {
    CalFeatureKind feature = CalFeatureKind::DispatchChecks;
    std::uint16_t reserved = 0;
    std::uint32_t ownerTask = 0;
    float expectedCount = 0.0f;
    float priorTicks = 0.0f;
};

struct CalMapData {
    CalMapHeader header{};
    std::vector<CalRegionDictEntry> regions;
    std::vector<CalTaskRow> tasks;
    std::vector<CalRegionEntry> regionEntries;
    std::vector<CalFeatureEntry> featureEntries;
};

bool writeCalMap01(const std::filesystem::path& path, const CalMapData& data);
bool readCalMap01(const std::filesystem::path& path, CalMapData& out);

// Phase-8 P8A-1: Transferable region-level Empirical-Bayes silicon calibration (GrhRegionCalibration01).
struct CalibratedPhysicalPriors {
    double localNotifyRunTicks = 2.0;
    double localNotifyLineTicks = 4.5;
    double boundaryCompareTicks = 1.0;
    double dispatchCheckTicks = 2.5;
    double branchMissTicks = 11.0;
    double sharedHelperTicks = 6.0;
    double fallbackTableTicks = 14.0;
};

struct CalibratedRegion {
    std::uint64_t stableKey = 0;
    std::uint64_t parentKey = 0;
    float multiplier = 1.0f;
    float posteriorVariance = 1.0f;
    float effectiveSamples = 0.0f;
    std::string regionName;
};

struct CalibratedState {
    std::string stateSymbol;
    float multiplier = 1.0f;
    float confidence = 0.0f;
};

struct RegionCalibrationData {
    std::uint32_t version = 1;
    std::uint64_t semanticFingerprint = 0;
    std::uint64_t compilerFingerprint = 0;
    std::uint32_t sourceThreads = 0;
    std::uint32_t sourceIslands = 0;
    std::uint32_t sourcePhysicalCcds = 0;
    CalibratedPhysicalPriors priors{};
    std::vector<CalibratedRegion> regions;
    std::vector<CalibratedState> states;
};

bool writeRegionCalibration01(const std::filesystem::path& path, const RegionCalibrationData& data);
bool readRegionCalibration01(const std::filesystem::path& path, RegionCalibrationData& out);

struct SiliconCalibrationOptions {
    double minMultiplier = 0.5;
    double maxMultiplier = 2.0;
    double residualTrust = 1.0; // 0 => pure prior (1.0), 1 => full fitted multiplier
    bool requireSemanticMatch = false;
    std::uint64_t expectedSemanticFingerprint = 0;
    bool allowTopologyTransfer = true;
};

struct SiliconCalibrationStats {
    std::size_t regionsLoaded = 0;
    std::size_t statesLoaded = 0;
    std::size_t stateDeclsMatched = 0;
    std::size_t opsCalibrated = 0;
    double meanMultiplier = 1.0;
    double minAppliedMultiplier = 1.0;
    double maxAppliedMultiplier = 1.0;
    bool valid = false;
};

// Phase-8 P8A-2: Execution-region auxiliary cost terms for RepCutScenarioTable.
enum class CostTermKind : std::uint8_t {
    Body = 0,
    Companion = 1,
    Dispatch = 2,
    BranchMiss = 3,
    BoundaryCompare = 4,
    NotificationRun = 5,
    NotificationLine = 6,
    SharedHelper = 7,
    FallbackTable = 8
};

struct RepCutCostTerm {
    std::uint32_t ownerUnit = 0;   // index in [0, numOps)
    std::uint32_t auxIndex = 0;    // row in auxiliaryScenarioBits / auxiliaryWorkloadTicks
    float ticks = 0.0f;            // active ticks when aux activity bit fires
    CostTermKind kind = CostTermKind::NotificationLine;
};

struct RepCutCostOptions {
    std::size_t scenarios = 96;
    bool physicalNotifications = true;
    bool provisionalCover = true;
    bool siliconCalibration = true;
    double analyticalTrust = 1.0; // trust-region blend in [0, 1] for physical aux terms
};

// Phase-8 P8A-3: Bit-parallel BoolDiff pairwise joint-activity horizontal cover workspace.
struct ActivityPairStats {
    std::uint32_t samples = 0;
    std::uint32_t both = 0;
    std::uint32_t onlyLeft = 0;
    std::uint32_t onlyRight = 0;
    double unionProbability = 0.0;
    double jaccard = 0.0;
};

struct CoverActivity {
    std::uint32_t id = 0;
    std::uint32_t memberCount = 0;
    std::array<std::uint32_t, 3> hits{};
    std::array<double, 3> maxUnion{1.0, 1.0, 1.0};
    std::array<double, 3> originalLiveTicks{};
    double activeBodyTicks = 0.0;
};

struct JointCoverOptions {
    std::uint32_t maxCandidates = 8;
    std::uint32_t maxMembers = 64;
    double maxCompanionRatio = 0.05;
    double minimumGainTicks = 0.5;
    bool requireEveryWorkload = true;
    bool protectColdMembers = true;
};

struct JointMergeContext {
    double dispatchCheckTicks = 2.0;    // saved static check / loadByte / clearByte
    double dispatchEnterTicks = 2.5;    // saved conditional entry when both wake together
    double eliminatedNotifyTicks = 0.0; // saved internal boundary publish+orByte per toggle
    std::array<double, 3> internalEdgeToggleProb{}; // per-workload toggle prob of eliminated internal edges
    double helperDeltaTicks = 0.0;      // positive => helper saving, negative => helper cost increase
    double provenReuseTicks = 0.0;      // mechanically proven storage/reload elimination
    double footprintPenaltyTicks = 0.0;
    double parallelismPenaltyTicks = 0.0;
};

struct JointCoverScore {
    std::array<double, 3> savedDispatch{};
    std::array<double, 3> savedPublication{};
    std::array<double, 3> companionPenalty{};
    std::array<double, 3> netGain{};
    double robustGain = 0.0;
    bool respectsCaps = false;
    bool profitable = false;
};

class Model;

class JointActivityWorkspace {
public:
    using CoverId = std::uint32_t;

    JointActivityWorkspace() = default;

    bool valid() const noexcept { return valid_ && wordsPerRow_ > 0 && numWorkloads_ > 0; }
    std::size_t workloadCount() const noexcept { return numWorkloads_; }
    std::size_t coverCount() const noexcept { return covers_.size(); }
    const JointCoverOptions& options() const noexcept { return options_; }
    const CoverActivity& cover(CoverId id) const noexcept { return covers_[id]; }
    std::span<const std::uint64_t> activityWords(CoverId id) const noexcept;
    void reserveCovers(std::size_t expectedCovers);
    std::uint64_t signatureHash(CoverId id) const noexcept;
    double meanWakeProb(CoverId id) const noexcept;
    bool isAlwaysCold(CoverId id) const noexcept;

    CoverId makeCover(std::span<const core::OperationId> members, double activeBodyTicksOverride = -1.0);
    ActivityPairStats compare(CoverId left, CoverId right, std::size_t workload) const noexcept;
    bool respectsUnionCaps(CoverId left, CoverId right) const noexcept;
    JointCoverScore scoreMerge(CoverId left, CoverId right, const JointMergeContext& ctx) const noexcept;
    CoverId merge(CoverId left, CoverId right);

private:
    friend class Model;

    const Model* model_ = nullptr;
    JointCoverOptions options_{};
    bool valid_ = false;
    std::size_t numWorkloads_ = 0;
    std::size_t wordsPerRow_ = 0;
    std::array<std::size_t, 3> wlWordBegin_{};
    std::array<std::size_t, 3> wlWordEnd_{};
    std::array<std::uint32_t, 3> wlSamples_{};
    std::array<double, 3> wlWeights_{1.0, 0.0, 0.0};
    std::vector<CoverActivity> covers_;
    std::vector<std::uint64_t> words_;
};

} // namespace wolvrix::lib::transform::guide

#endif
