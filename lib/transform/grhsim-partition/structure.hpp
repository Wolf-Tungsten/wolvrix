#pragma once

#include "transform/grhsim-partition/partition.hpp"

#include <filesystem>

namespace wolvrix::lib::transform::partition {

void writeStructureStats(const std::filesystem::path& directory, const core::Graph& graph,
                         const Schedule& schedule, const Stats& stats,
                         std::size_t prefixDepth, std::string_view retainedInstance);

} // namespace wolvrix::lib::transform::partition
