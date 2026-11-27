#ifndef WOLVRIX_TRANSFORM_GRHSIM_VALIDATION_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_VALIDATION_HPP

#include "core/wolvrix.hpp"

namespace wolvrix::lib::transform::grhsim {

inline constexpr std::string_view kPartition = "grhsim.partition";
inline constexpr std::string_view kComputePartitionOrder = "grhsim.computePartitionOrder";

// Execution progress is derived from the facts produced by each pass.
// The empty string denotes a graph that has not entered the simulation flow.
std::string simulationStage(const core::Graph& graph);
std::string verifyGraph(const core::Graph& graph);
void markExecutionFailed(core::Graph& graph, std::string_view pass);

} // namespace wolvrix::lib::transform::grhsim

#endif
