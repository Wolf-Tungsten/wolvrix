#pragma once

#include "transform/grhsim-partition/partition.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::emit { struct Shape; }
namespace wolvrix::lib::transform::detail { struct HyperGraph; }

namespace wolvrix::lib::transform::partition {

struct StaticStatePrice {
    uint64_t bytes = 1, leafBytes = 1, elements = 1;
    uint32_t p2Q = 256, p3Q = 256, locQ = 0;
    bool isArray = false, noNewExport = false;
};

struct StaticStateInfo : StaticStatePrice {
    core::OperationId decl;
    uint64_t bits = 1;
    uint32_t writerCount = 0, ownerVertex = UINT32_MAX;
    bool protectedGiant = false;
};

// Indexed by operation. Costs are Q8 and probabilities use 65535 for unity.
struct StaticPredefModel {
    bool activityEnabled = false;
    bool w2Activity = false, w2Refine = false, w2Split = false;
    double splitScale = 1;
    // Allocated only by the independent frozen-cut observer.
    std::vector<uint64_t> observedDepth;
    std::vector<uint8_t> shared, uncertain;
    std::vector<uint32_t> bodyQ, liveQ;
    std::vector<uint16_t> wakeQ, enableQ, stateToggleQ;
    std::vector<uint32_t> stateWriters;

    double bodyTicks(core::OperationId op) const noexcept;
    double liveTicks(core::OperationId op) const noexcept;
    double wakeProb(core::OperationId op) const noexcept;
    double enableProb(core::OperationId op) const noexcept;
    double stateToggleRate(core::OperationId decl) const noexcept;
    uint32_t writerCount(core::OperationId decl) const noexcept;
    uint64_t clusterLiveTicks(std::span<const core::OperationId> members) const noexcept;
    void reserveOps(std::size_t count);
    void inherit(core::OperationId original, core::OperationId clone);
};

// Tree discovery is in model units. Waits, dispatch and publication stay in ticks.
struct StaticSplitPolicy {
    bool enabled;
    double rho;
    explicit StaticSplitPolicy(const StaticPredefModel* m)
        : enabled(m && m->w2Split), rho(enabled ? m->splitScale : 1) {}
    double margin(bool hot, bool mega, bool wide) const noexcept;
    static double overhead(bool mega, unsigned ways, unsigned values, unsigned bytes) noexcept;
    static double gain(double start, double ticks, double release, double last,
                       double overhead, double residual) noexcept;
};

struct StaticCutFeatures {
    std::vector<uint32_t> wideQ, opCodeUnits;
    std::vector<uint8_t> opLimbHeavy, opIndexed;
    std::vector<uint64_t> depthQ, liveDepthQ;
    std::size_t sanitized = 0;
    unsigned sweeps = 0;
    double densityResidual = 0, cellResidual = 0;
    double featureMs = 0, activityMs = 0, activityResidual = 0;
    double wakeMean = 1, wakeP10 = 1, wakeP50 = 1, wakeP90 = 1;
};

void dumpStaticTasks(const char* path, const core::Graph& graph, const Schedule& schedule,
                     std::span<const uint32_t> localIndex, const emit::Shape* shape = nullptr);
uint64_t storageBytesOf(const core::LogicalType& type) noexcept;
StaticStatePrice priceStaticState(const core::LogicalType& type, uint32_t writers,
                                  double toggleRate, bool provenImmutable = false) noexcept;
StaticCutFeatures buildStaticFeatures(const core::Graph& graph, const Schedule& schedule,
                                      std::size_t size, StaticPredefModel& model);
// Optional test observation of final bit density, nonzero and word/cell change.
struct StaticValue {
    float b = 0.5f, z = 0.5f, a = 0.25f, cell = 0.25f;
};
void evaluateStaticActivity(const core::Graph& graph, const Schedule& schedule, std::size_t size,
                            StaticCutFeatures& features, StaticPredefModel& model,
                            std::vector<StaticValue>* observations = nullptr);

struct StaticVertex {
    uint64_t body = 0, live = 0, wide = 0, privateQ = 0, privateLiveQ = 0, depth = 0, liveDepth = 0;
    uint64_t count = 0, code = 0, heavy = 0, indexed = 0;
    double pressure = 0, score = 0, mega = 0;
    bool pinned = false;
};

using StaticIndices = std::vector<uint32_t>;
struct SharedCone {
    StaticIndices consumers;
    uint64_t bodyQ, liveQ, liveDepthQ;
    uint32_t representative;
    double mass;
};
struct StaticPlacement {
    std::vector<SharedCone> cones;
    uint64_t liveScale = 1, liveMax = 0;
    void liveMegas(const StaticPredefModel& model, uint32_t p, uint32_t lanes,
                   std::span<const StaticIndices* const> sets, const std::vector<StaticIndices>& inputs);
    StaticCutFeatures features;
    std::vector<StaticVertex> vertices;
    std::vector<StaticStateInfo> states;
    std::span<const core::OperationId> units;
    StaticIndices declToSid, readState, mega;
    std::vector<StaticIndices> readers;
    std::vector<uint8_t> readersSat;
    uint64_t satMass = 0;
    std::size_t satOps = 0, giants = 0, admitted = 0;
    double gamma = 0, km1Ms = 0;

    void accumulate(const StaticPredefModel& model, uint32_t op, std::span<const uint32_t> dst);
    void detectMega(uint32_t p, bool activity);
    void admitGiants(const Schedule& schedule, uint32_t p, const StaticIndices& body,
                     const std::vector<StaticIndices>& inputs, const StaticIndices& vertex,
                     const std::vector<std::pair<uint32_t, uint32_t>>& outputs,
                     const std::vector<std::pair<uint64_t, uint32_t>>& declarations,
                     const StaticIndices& state, StaticIndices& parent, std::vector<uint8_t>& protect,
                     std::size_t primaryCount = SIZE_MAX);
};

// Closure reference counts and masks are shared with the subsequent clone pass.
struct StaticClosureView {
    const std::vector<StaticIndices>& inputs;
    const StaticIndices& cost;
    const std::vector<StaticIndices>& roots;
    std::vector<StaticIndices>& refs;
    std::vector<uint64_t>& members;
    std::vector<uint64_t>& load;
    StaticIndices& part;
};

struct StaticMove {
    uint32_t vertex, dst;
};

struct StaticTrial {
    std::vector<StaticMove> moves;
    uint32_t cap = 32768;
};

struct StaticMetrics {
    double objective = 0, collision = 0, maxMega = 0, cp = 0;
    std::array<double, 4> skew{}, peak{};
    uint64_t active = 0, work = 0, live = 0, exports = 0, bits = 0, bytes = 0;
    uint64_t p2 = 0, p3 = 0, peak2 = 0, peak3 = 0, exportBytes = 0, readBytes = 0;
};

struct StaticRefineStats {
    StaticMetrics initial, final;
    std::array<std::size_t, 5> moves{};
    std::size_t replicaRejected = 0, swaps = 0, trials = 0, visits = 0;
    std::size_t pin = 0, array = 0, ops = 0, exp = 0, bits = 0, bytes = 0, obj = 0, abort = 0;
    // Active ops, body Q8, exports, remote bits and storage bytes.
    std::array<uint64_t, 5> limits{}, maxExcess{};
    std::array<std::size_t, 5> blocked{};
    std::size_t skipped = 0, maxMegaVisits = 0;
    double refineMs = 0;
    std::vector<std::array<uint64_t, 4>> islandWork;
};

StaticRefineStats refineStatic(StaticClosureView view, const transform::detail::HyperGraph& h,
                               const StaticPlacement& data, const StaticPredefModel& model,
                               uint32_t lanes, std::span<const StaticTrial> oracle = {});

void logStaticPlacement(const Schedule& schedule, const transform::detail::HyperGraph& h, const StaticIndices& part,
                        const StaticPlacement& data, const StaticPredefModel& model, const HierGeometry& geometry,
                        const StaticRefineStats& stats, bool predefined);
} // namespace wolvrix::lib::transform::partition
