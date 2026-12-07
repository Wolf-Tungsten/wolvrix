#ifndef WOLVRIX_TRANSFORM_GRHSIM_GUIDE_STATIC_ACTIVITY_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_GUIDE_STATIC_ACTIVITY_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::guide {

inline constexpr std::string_view activityAttr = "f54.activity";
inline constexpr std::string_view activityMetadata = "f54.activity-default";
inline constexpr std::string_view valueActivitiesMetadata = "f54.value-activities";
inline constexpr double defaultActivity = 1.0;
inline constexpr double unitCost = 1.0;

bool annotateActivity(core::Graph& graph, std::size_t threads);
double activity(const core::Graph& graph, core::OperationId operation);
double activity(const core::Graph& graph, core::ValueId value);
void setActivity(core::Graph& graph, core::OperationId operation, double rate);
void setActivity(core::Graph& graph, core::ValueId value, double rate);
double sumOperationActivity(const core::Graph& graph, std::size_t threads);

std::unique_ptr<core::Pass> makeGuideStaticActivityPass(std::span<const std::string_view> arguments,
                                                      std::string& error);

} // namespace wolvrix::lib::transform::guide

#endif
