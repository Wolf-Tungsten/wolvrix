#ifndef WOLVRIX_TRANSFORM_GRHSIM_STATS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_STATS_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::event_staged {

inline constexpr std::string_view statsPassName = "grhsim-stats";

std::unique_ptr<core::Pass> makeSimplifyStatsPass(std::span<const std::string_view> arguments,
                                                 std::string& error);
std::unique_ptr<core::Pass> makePartitionStatsPass(std::span<const std::string_view> arguments,
                                                  std::string& error);
std::unique_ptr<core::Pass> makeEmitStatsPass(std::span<const std::string_view> arguments,
                                             std::string& error);

} // namespace wolvrix::lib::transform::event_staged

#endif
