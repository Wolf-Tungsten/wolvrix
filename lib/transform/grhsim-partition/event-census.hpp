#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EVENT_CENSUS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EVENT_CENSUS_HPP

#include <filesystem>

namespace wolvrix::lib::core {
class Graph;
}

namespace wolvrix::lib::transform::partition {
struct Cones;

void writeEventCensus(const std::filesystem::path& path, const core::Graph& graph, const Cones& cones,
                      bool canonicalRoots = false);

} // namespace wolvrix::lib::transform::partition

#endif
