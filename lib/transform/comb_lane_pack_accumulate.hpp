#ifndef WOLVRIX_TRANSFORM_COMB_LANE_PACK_ACCUMULATE_HPP
#define WOLVRIX_TRANSFORM_COMB_LANE_PACK_ACCUMULATE_HPP

#include "core/wolvrix.hpp"

#include <unordered_set>

namespace wolvrix::lib::transform::detail {

// Recognition shared with the future accumulate-sink port. The returned data
// values must retain their mux/add structure for bank lowering.
std::unordered_set<core::ValueId, core::ValueIdHash> findAccumulateDataRoots(const core::Graph& graph);

} // namespace wolvrix::lib::transform::detail

#endif
