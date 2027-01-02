#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_MTASK_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_MTASK_HPP

#include "core/wolvrix.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wolvrix::lib::transform::guide {
class Model;
}

namespace wolvrix::lib::transform::partition {

struct Node;
struct Schedule;

uint64_t computeNodeCost(const core::Graph& graph, const Node& node);

enum class SelectiveNbaMode : uint8_t {
    Off = 0,
    Depth44 = 1,
    WarHubDepth = 2,
    WarHub = 3,
    CpWeighted = 4,
};

struct MTaskWait {
    uint32_t thread = 0;
    uint32_t step = 0;
    uint16_t earlyTicket = UINT16_MAX;
    bool operator==(const MTaskWait&) const = default;
};

struct MTask {
    uint32_t id = 0;
    uint32_t thread = 0;
    uint32_t step = 0; // One-based on this thread.
    uint32_t homeCcd = 0;    // Physical CCD p in [0..P-1].
    uint32_t homeIsland = 0; // Logical island i in [0..I-1] (equals homeCcd when I == P).
    std::size_t slotBegin = 0;
    std::size_t slotCount = 0; // Real entries in Schedule::compute, without padding.
    uint64_t cost = 0;
    uint64_t bLevel = 0; // Critical-path bottom-level priority (dynamic when guide present).
    bool hasTop = false;
    bool fixedWorker = false; // When true, ComputePlan::schedule() must keep task pinned to `thread`.
    uint16_t earlyTicket = UINT16_MAX; // Island-local completion slot, independent of lane progress.
    std::vector<MTaskWait> waits;
    bool operator==(const MTask&) const = default;
};

enum class PlacementMode : uint8_t {
    Serial = 0,
    SingleCcdKm1 = 1,
    HierarchicalKm1 = 2,
    LegacyFallback = 3,
};

constexpr std::string_view placementModeName(PlacementMode mode) noexcept {
    switch (mode) {
    case PlacementMode::Serial: return "serial";
    case PlacementMode::SingleCcdKm1: return "single-ccd-km1";
    case PlacementMode::HierarchicalKm1: return "hierarchical-km1";
    case PlacementMode::LegacyFallback: return "legacy";
    }
    return "legacy";
}

struct SpanAuditStage {
    std::string name;
    std::size_t nodes = 0;
    std::size_t edges = 0;
    uint64_t staticWork = 0;
    uint64_t staticSpan = 0;
    uint64_t calibratedWork = 0;
    uint64_t calibratedSpan = 0;
    double scenarioMeanSpan = 0.0;
    double scenarioP95Span = 0.0;
    std::size_t depth = 0;
    bool operator==(const SpanAuditStage&) const = default;
};

struct MTaskSchedule {
    std::size_t simThreads = 1;
    std::vector<MTask> tasks;
    uint64_t totalCost = 0;
    uint64_t criticalPathCost = 0;
    uint64_t maxThreadCost = 0;
    std::size_t dagEdges = 0;
    std::size_t crossThreadWaits = 0;
    bool freezeSchedule = false;
    PlacementMode placementMode = PlacementMode::LegacyFallback;
    std::vector<SpanAuditStage> spanAudit;
    bool operator==(const MTaskSchedule& other) const {
        return simThreads == other.simThreads && tasks == other.tasks &&
               totalCost == other.totalCost && criticalPathCost == other.criticalPathCost &&
               maxThreadCost == other.maxThreadCost && dagEdges == other.dagEdges &&
               crossThreadWaits == other.crossThreadWaits &&
               freezeSchedule == other.freezeSchedule;
    }
};

struct MTaskPlanOptions {
    bool hierarchical = true;
    std::size_t interCcdLatencyRatio = 4;
    std::size_t targetTasks = 0;
    SelectiveNbaMode selectiveNbaMode = SelectiveNbaMode::CpWeighted;
    std::size_t selectiveNbaDepthCap = 44;
    std::size_t selectiveNbaWarCap = 350;
    std::size_t selectiveNbaBudget = 256;
    bool producerFirstLanes = true;
    bool warSparseOnly = true;
};

// Two publishers may share a non-atomic destination only if they are
// ordered in every projection that retains both. Task IDs are topological.
class MTaskOrder {
public:
    void include(const std::vector<std::vector<std::size_t>>& predecessors, const std::vector<bool>& keep);
    bool ordered(std::size_t a, std::size_t b) const;

private:
    std::size_t words_ = 0;
    std::vector<std::uint64_t> rows_;
};

// Include all slots of retained tasks, since disabled slots can share dispatch bytes.
std::vector<std::vector<std::size_t>> projectMTaskPredecessors(const core::Graph& graph, const Schedule& schedule,
                                                              const std::vector<bool>& keep,
                                                              std::optional<std::size_t> inactiveReader = std::nullopt);

void applySelectiveNba(const core::Graph& graph, Schedule& schedule, std::size_t threads,
                       const guide::Model* model = nullptr,
                       const MTaskPlanOptions& options = {});
void planMTasks(const core::Graph& graph, Schedule& schedule);
void planMTasks(const core::Graph& graph, Schedule& schedule, const guide::Model* model,
                const MTaskPlanOptions& options = {});

// Deterministic native KM1 hypergraph partitioner & warm-start V-cycle improver
// (used by outer C-CCD RepCut, multi-CCD MTask placement, and intra-island k-way cut).
std::optional<std::vector<std::uint32_t>> partitionHypergraphKm1(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::size_t numBlocks,
    double imbalance,
    std::size_t seed,
    std::size_t solverThreads,
    std::string& error);

std::optional<std::vector<std::uint32_t>> improvePartitionHypergraphKm1(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::span<const std::uint32_t> initialPartition,
    std::size_t numBlocks,
    double imbalance,
    std::size_t numVcycles,
    std::size_t seed,
    std::size_t solverThreads,
    std::string& error);

// Pre-extracted island-local dependency edges built once in planHierarchicalStateWorkers
// (avoids O(I * (E + S + N_op)) repeated full-graph rescans inside planMTasksIsland).
struct IslandGraphSlice {
    std::vector<std::size_t> nodes;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges; // local (u, v) edges (comb + WAR + WAW + ext)
};

struct StateAccessCost {
    double prior, reader, writer;
};
using StateAccessTable = std::unordered_map<std::string_view, StateAccessCost>;

// 2. Independent 1xB intra-island MTask DAG planner for a single RepCut island `islandId`.
void planMTasksIsland(
    const core::Graph& graph,
    const Schedule& schedule,
    std::span<const std::size_t> islandNodes,
    std::uint32_t islandId,
    std::uint32_t physicalCcd,
    std::uint32_t lanesPerIsland,
    std::span<const std::uint32_t> multiExportComp,
    std::span<const std::uint8_t> hasExportWriter,
    std::span<const std::uint8_t> isExportedState,
    const guide::Model* model,
    std::vector<MTask>& outTasks,
    std::vector<std::size_t>& outComputeOrder,
    const IslandGraphSlice* prebuiltSlice = nullptr,
    std::uint64_t* outIslandLiveCP = nullptr,
    std::size_t* outIslandDagEdges = nullptr,
    std::span<const std::uint64_t> nodeExportCommitCost = {},
    const StateAccessTable* access = nullptr);

} // namespace wolvrix::lib::transform::partition

#endif
