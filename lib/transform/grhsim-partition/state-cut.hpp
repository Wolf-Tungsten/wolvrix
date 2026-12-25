#pragma once

#include "transform/grhsim-partition/partition.hpp"

namespace wolvrix::lib::transform::partition {

void cutStateCones(core::Graph& graph, Schedule& schedule, std::size_t threads);
void planStateWorkers(const core::Graph& graph, Schedule& schedule);

} // namespace wolvrix::lib::transform::partition
