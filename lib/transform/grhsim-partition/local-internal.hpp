#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_LOCAL_INTERNAL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_LOCAL_INTERNAL_HPP

#include "transform/grhsim-partition/local.hpp"

#include <functional>

namespace wolvrix::lib::transform::partition {

// Rebuild each node's plan for the emission verifier without retaining a second full plan.
void replayLocalNodes(const core::Graph& graph, const Schedule& schedule, const LocalOptions& options,
                      std::size_t threads,
                      const std::function<void(std::size_t, const LocalNode&, const LocalStats&)>& check);

} // namespace wolvrix::lib::transform::partition

#endif
