#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_DEMAND_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_DEMAND_HPP

#include "transform/grhsim-partition/partition.hpp"

namespace wolvrix::lib::transform::partition {
bool demandEnabled();
std::shared_ptr<DemandPlan> planDemand(core::Graph& graph);
} // namespace wolvrix::lib::transform::partition

#endif
