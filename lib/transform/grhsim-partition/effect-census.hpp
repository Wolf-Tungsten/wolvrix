#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EFFECT_CENSUS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EFFECT_CENSUS_HPP

#include "transform/grhsim-partition/events.hpp"

#include <filesystem>
#include <span>

namespace slang {
class JsonWriter;
}

namespace wolvrix::lib::transform::partition {

inline constexpr std::uint32_t kNoCensusNode = UINT32_MAX;

enum class EffectGroup { Guard, State, Call };

constexpr std::uint8_t effectGroupBit(EffectGroup group) noexcept
{
    return static_cast<std::uint8_t>(1u << static_cast<unsigned>(group));
}

struct EffectNode {
    EventId event;
    std::uint8_t mergeRules = 0;
    std::vector<core::OperationId> effects;
    std::vector<core::OperationId> absorbed;
};

struct EffectAggregation {
    std::vector<EffectNode> nodes;
    std::vector<std::uint32_t> ownerByOp;
    std::vector<std::pair<core::OperationId, core::OperationId>> writerOrder;
    std::vector<std::pair<core::OperationId, core::OperationId>> callOrder;
    std::size_t absorbedOperations = 0;
};

enum class EffectEdgeKind : std::uint8_t {
    Data = 1,
    ReadBeforeWrite = 2,
    WriterOrder = 4,
    EffectOrder = 8,
};

struct EffectArc {
    std::uint32_t to;
    std::uint8_t kinds;
    std::uint32_t stateReader = kNoCensusNode;

    bool has(EffectEdgeKind kind) const noexcept
    {
        return (kinds & static_cast<std::uint8_t>(kind)) != 0;
    }
};

struct EffectCensusSnapshot {
    struct OperandRow {
        std::uint32_t generation = 0;
        std::uint32_t first = 0;
        std::uint32_t last = 0;
    };

    std::vector<OperandRow> rows;
    std::vector<core::ValueId> internalOperands;
    std::vector<bool> fullyLocalValues;
};

void writeCensusOperation(slang::JsonWriter& writer, const core::Graph& graph,
                          core::OperationId operation);
std::vector<std::uint32_t> collectSemanticOwnersForCensus(const core::Graph& graph, const Cones& cones);
bool relaxEffectOrder(const core::Graph& graph, core::OperationId op, ThreadsDpi threadsDpi);
EffectAggregation collectEffectAggregation(const core::Graph& graph, const Cones& cones,
                                           const EventAnalysis& analysis, slang::JsonWriter* writer = nullptr,
                                           std::span<const core::OperationId> nba = {}, bool recordMergeRules = false,
                                           std::size_t simThreads = 1, ThreadsDpi threadsDpi = ThreadsDpi::None,
                                           const StateCut* cut = nullptr);
void partitionEventNodes(const core::Graph& graph, Schedule& schedule, std::size_t threads,
                         const guide::Model& model, std::ostream* semanticOwnership,
                         const guide::Model* jointActivityModel = nullptr);
EventGuideMetrics collectEventGuideMetrics(const core::Graph& graph, const Schedule& schedule,
                                          const EventAnalysis& analysis, const guide::Model& model);
std::vector<std::uint32_t> writeEffectDag(slang::JsonWriter& writer, const core::Graph& graph,
                                         const Cones& cones, const EventAnalysis& analysis,
                                         const EffectAggregation& aggregation,
                                         std::span<const std::uint32_t> semanticOwnerByOp);
EffectCensusSnapshot writeEffectCensus(const std::filesystem::path& path, const core::Graph& graph,
                                       const Cones& cones, const Schedule& schedule, bool captureForBaseline);
std::filesystem::path writeEffectCensusBaseline(const std::filesystem::path& path, const core::Graph& graph,
                                                const Schedule& schedule, const EffectCensusSnapshot& snapshot);

} // namespace wolvrix::lib::transform::partition

#endif
