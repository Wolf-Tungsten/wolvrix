#ifndef WOLVRIX_TRANSFORM_GRHSIM_STAGE3_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_STAGE3_HPP

#include "transform/grhsim-stage3/shape.hpp"

namespace wolvrix::lib::transform::stage3 {

inline constexpr std::string_view modelVersion = "f54-m3-r32-v1";

std::vector<std::string> verifyShape(const core::Graph& graph,
                                     const stage2::Schedule& schedule,
                                     const Shape& shape, std::size_t threads,
                                     const LocalPlan* local = nullptr);
std::unique_ptr<core::Pass> makeStage3Pass(std::string_view name,
                                         std::span<const std::string_view> arguments,
                                         std::string& error);

} // namespace wolvrix::lib::transform::stage3

#endif
