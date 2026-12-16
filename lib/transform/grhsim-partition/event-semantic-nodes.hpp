#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EVENT_SEMANTIC_NODES_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EVENT_SEMANTIC_NODES_HPP

#include "effect-census.hpp"

namespace wolvrix::lib::transform::partition {

struct EventNodeOwnership {
    std::vector<std::uint32_t> ownerByOp;
    std::vector<core::OperationId> representatives;
    std::vector<std::uint32_t> decodeFamilyByNode;
};

// A2 node IDs stay fixed. Resolve the other owners by visiting units in reverse
// SSA topological order. NBA writes have no node owner.
EventNodeOwnership formEventNodes(const core::Graph& graph, Schedule& schedule,
                                 const EventAnalysis& analysis, const EffectAggregation& aggregation,
                                 std::span<const core::OperationId> nba);
void writeEventNodeOwnership(std::ostream& output, const core::Graph& graph, const EventAnalysis& analysis,
                             const EffectAggregation& aggregation, const EventNodeOwnership& ownership,
                             std::span<const DecodeFamily> decodeFamilies, std::span<const core::OperationId> nba);

} // namespace wolvrix::lib::transform::partition

#endif
