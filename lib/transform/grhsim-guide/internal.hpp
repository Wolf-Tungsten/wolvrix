#ifndef WOLVRIX_TRANSFORM_GRHSIM_GUIDE_INTERNAL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_GUIDE_INTERNAL_HPP

#include "transform/grhsim-guide/model.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::guide {

using Word = std::uint64_t;
inline constexpr Word allActiveWord = std::numeric_limits<Word>::max();

struct SignatureRows {
    static SignatureRows singleWords(std::vector<Word> records);
    static SignatureRows load(const std::filesystem::path& path, std::size_t expectedKeys, bool allowAbsent);

    BitView view(std::uint32_t ordinal) const noexcept
    {
        return {std::span<const Word>(words).subspan(offsets[ordinal], wordsPerRow), samples};
    }

    std::size_t samples = 0;
    std::size_t wordsPerRow = 0;
    std::vector<std::size_t> offsets;
    std::vector<Word> words;
};

using SizeTable = std::map<std::pair<core::OperationKind, std::size_t>, std::size_t>;

struct SerializedIndex {
    struct Entry {
        std::uint32_t generation = 0;
        std::uint32_t ordinal = 0;
    };

    template <typename Id>
    void add(std::uint32_t ordinal, Id id)
    {
        if (id.index >= slots.size())
            slots.resize(static_cast<std::size_t>(id.index) + 1);
        slots[id.index] = {id.generation, ordinal};
    }

    template <typename Id>
    std::uint32_t find(core::GraphId graph, Id id) const noexcept
    {
        if (id.graph != graph || id.index >= slots.size() || id.generation != slots[id.index].generation)
            return 0;
        return slots[id.index].ordinal;
    }

    std::vector<Entry> slots;
};

struct WindowWord {
    std::size_t index = 0;
    Word mask = 0;
    bool first = false;
};

struct WorkloadSpan {
    std::size_t wordBegin = 0;
    std::size_t wordCount = 0;
    double weight = 1.0;
    std::size_t validPhases = 0;
    std::size_t validTransitions = 0;
    std::size_t validRising = 0;
    std::size_t validFalling = 0;
    std::size_t validOther = 0;
    std::string label;
};

struct PortableScenarioSlot {
    std::uint32_t wordIdx = 0;
    std::uint8_t bitPos = 0;
    std::uint16_t workloadIdx = 0;
};

struct Model::Data {
    static constexpr std::size_t unchanged = std::numeric_limits<std::size_t>::max();

    core::GraphId graph;
    ModelSource source = ModelSource::Empty;
    GuideUse guideUse = GuideUse::Full;
    SerializedIndex values;
    SerializedIndex operations;
    SignatureRows changed;
    SignatureRows needed;
    SignatureRows conditions;
    std::filesystem::path profilePrefix;
    std::size_t profileOperations = 0;
    std::vector<Word> predefinedStateChanges;
    std::unordered_map<std::uint32_t, Word> overlappingWrites;
    std::vector<std::size_t> operationSizes;
    SizeTable sizes;

    // BoolDiff multi-workload storage & O(1) caches.
    std::vector<WorkloadSpan> workloads;
    std::vector<WindowWord> explicitWindowChunks;
    SignatureRows boolDiffStateChanges;
    SignatureRows boolDiffOpFolded; // offsets[id] == unchanged => fallback to needed.view(id)
    std::vector<float> valToggleBlend;
    std::vector<float> valToggleMax;
    std::vector<float> valTrueBlend;
    std::vector<std::uint8_t> valIsConst;
    std::vector<std::uint8_t> valHasRecord;
    std::vector<float> opWakeBlend;
    std::vector<float> opWakeMax;
    std::vector<float> opFalseWake;
    std::vector<std::uint8_t> opHasRecord;
    std::unordered_map<std::uint32_t, float> stateChangeBlend; // keyed by stateDecl op ordinal

    double coldFloor = 0.02;
    double dispatchCost = 4.0;
    double robustBlendWeight = 0.8;

    // Optional measured RDTSC per-operation weights (in Zen-4 ticks/cycle).
    // Clones share their root op's weight evenly (opRdtscTicks[root] / opRdtscCloneCount[root])
    // so mass is strictly conserved across duplicateSmallCones / splitEventWriteData!
    std::vector<float> opRdtscTicks;
    std::vector<std::uint32_t> opRdtscRoot;
    std::vector<std::uint32_t> opRdtscCloneCount;
    double rdtscModelToTickScale = 1.0;
    double rdtscBlend = 0.85;
    bool hasRdtscWeights = false;

    // Optional multi-scenario duration vectors (sparse per-root-op rows, sharing opRdtscRoot/CloneCount).
    static constexpr std::uint32_t noScenarioRow = std::numeric_limits<std::uint32_t>::max();
    std::size_t scenarioCount = 0;
    std::vector<std::string> scenarioWorkloads;
    std::vector<double> scenarioWorkloadWeights;
    std::vector<std::uint32_t> opScenarioRow; // indexed by root op ordinal
    std::vector<float> scenarioTicks;         // flat: row * scenarioCount + s
    double scenarioBlend = 0.85;

    // Wave 5.0/5.1 phase-conditional masks, Zen-4 op cost basis, validity mask & portable scenarios.
    cost::CostEpoch costEpoch{};
    TargetTopology targetTopology{};
    cost::HwCostPriors hwPriors{};
    std::vector<Word> validTransWords;
    std::vector<Word> risingPhaseWords;
    std::vector<Word> fallingPhaseWords;
    std::vector<Word> otherPhaseWords;
    std::vector<float> opZen4BodyTicks;
    std::vector<std::uint8_t> opModeled;
    std::vector<std::uint8_t> opIsEventOp;
    std::vector<std::uint8_t> opIsGatherRead;
    std::vector<std::uint8_t> opIsExternal;

    // Phase-8 P8A-1: Transferable region-calibrated intrinsic body multipliers (never split on clones!).
    bool hasSiliconCalibration = false;
    CalibratedPhysicalPriors calibratedPriors{};
    std::vector<float> opCalMultiplier;
    std::vector<float> opCalConfidence;
    bool hasPortableScenarios = false;
    bool portableDirty = false;
    std::uint64_t portableBuiltFoldId = 0;
    std::size_t portableWordsPerOp = 0;
    std::vector<PortableScenarioSlot> portableSlots;
    std::vector<std::uint32_t> portableOpRow; // indexed by op ordinal; noScenarioRow => always zero
    std::vector<Word> portableOpBits;         // flat: row * portableWordsPerOp
};

struct Model::EventNeeds {
    static constexpr auto unchanged = std::numeric_limits<std::size_t>::max();
    std::uint64_t foldId = 0;
    SignatureRows rows;
};

} // namespace wolvrix::lib::transform::guide

#endif
