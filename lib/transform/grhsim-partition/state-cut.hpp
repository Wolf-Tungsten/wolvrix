#pragma once

#include "transform/grhsim-partition/partition.hpp"

namespace wolvrix::lib::transform::guide {
class Model;
}

namespace wolvrix::lib::transform::partition {

void cutStateCones(core::Graph& graph, Schedule& schedule, std::size_t threads,
                   guide::Model* model = nullptr);
void planStateWorkers(const core::Graph& graph, Schedule& schedule,
                      const guide::Model* model = nullptr, std::size_t threads = 1);

} // namespace wolvrix::lib::transform::partition
