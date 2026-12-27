#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SHAPE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SHAPE_HPP

#include "transform/grhsim-emit/shape.hpp"

#include <optional>
#include <string_view>

namespace wolvrix::lib::transform::guide {
class Model;
}

namespace wolvrix::lib::transform::partition {

enum class GuardPurpose { Lowering, PackingCost };

// Shared store eligibility, followed by the stricter commit and guard checks.
bool useBranchlessStateWrite(const core::Graph& graph, core::OperationId write, const core::LogicalType& type,
                             const emit::ActivityPlan& activity, std::size_t state, std::size_t slot,
                             bool deferred);
bool useBranchlessCommitWrite(const core::Graph& graph, core::OperationId write, const core::LogicalType& type,
                              const emit::ActivityPlan& activity, std::size_t state, std::size_t slot,
                              bool deferred);
bool useBranchlessWriteGuard(const core::Graph& graph, core::OperationId write, const core::LogicalType& type,
                             const emit::ActivityPlan& activity, std::size_t state, std::size_t slot,
                             bool deferred);

GuardedWrites planGuardedWrites(const core::Graph& graph, const Node& node, const LocalValues& persistent,
                                bool eventTwoLayer = false, const LocalValues* retained = nullptr,
                                GuardPurpose purpose = GuardPurpose::Lowering, std::size_t segmentMaxOps = 4096);

emit::Shape planShape(const core::Design& design, const core::Graph& graph, const Schedule& schedule,
                     std::size_t threads, std::size_t maxFunctionOps = 64,
                     bool dynamicCounts = false, const LocalPlan* local = nullptr,
                     bool preciseRoundContinuation = false,
                     bool activityWordRegisters = emit::defaultActivityWordRegisters,
                     bool elidePerfCounters = emit::defaultElidePerfCounters,
                     bool segmentLargeSupernodes = false, bool sampleState = false,
                     std::optional<std::size_t> segmentMaxOps = std::nullopt,
                     bool gsimByteDispatch = false, bool backdoor = false, std::string_view publicTop = {},
                     const guide::Model* guideModel = nullptr);

std::vector<std::string> verifyLocalPlan(const core::Graph& graph, const Schedule& schedule,
                                        const LocalPlan& plan, std::size_t threads);
std::vector<std::string> verifyShape(const core::Graph& graph, const Schedule& schedule,
                                   const emit::Shape& shape, std::size_t threads,
                                   const LocalPlan* local = nullptr);

} // namespace wolvrix::lib::transform::partition

#endif
