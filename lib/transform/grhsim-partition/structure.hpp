#pragma once

#include "transform/grhsim-partition/partition.hpp"

#include <filesystem>

namespace wolvrix::lib::transform::partition {

// Opt-in evidence from the actual compact order used by TopoMinCut. The
// diagnostic snapshot is transient and is not part of a schedule checkpoint.
struct StructureCrossValuePacking {
    static constexpr uint32_t missing = UINT32_MAX;

    enum class PrivateProducerDecision : uint8_t {
        Unknown, SourceProtected, OtherUse, SameOwner, DestinationProtected, EffectInterval, Capacity, Moved
    };
    enum class Protection : uint8_t { None, Decoder, External, Weight, Other };

    struct Operation {
        uint32_t owner = missing;
        uint32_t generation = 0;
        PrivateProducerDecision privateDecision = PrivateProducerDecision::Unknown;
    };

    struct Node {
        std::size_t capacityThrough;
        uint32_t interval;
        uint32_t run;
        uint32_t box;
        Protection protection;
        std::vector<uint32_t> successors;
    };

    std::vector<Operation> operations;
    std::vector<Node> nodes;
    std::vector<std::vector<uint32_t>> inlineReaders;
};

bool crossValueStructureEnabled();

std::string statePath(const core::Graph& graph, core::OperationId declaration);

void writeStructureStats(const std::filesystem::path& directory, const core::Graph& graph,
                         const Schedule& schedule, const Stats& stats,
                         std::size_t prefixDepth, std::string_view retainedInstance);

} // namespace wolvrix::lib::transform::partition
