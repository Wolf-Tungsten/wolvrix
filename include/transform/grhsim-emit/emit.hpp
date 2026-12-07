#ifndef WOLVRIX_TRANSFORM_GRHSIM_EMIT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EMIT_HPP

#include "transform/grhsim-emit/shape.hpp"

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view modelVersion = "f54-m3-r37-v1";

std::vector<std::string> verifyShape(const core::Graph& graph,
                                     const partition::Schedule& schedule,
                                     const Shape& shape, std::size_t threads,
                                     const LocalPlan* local = nullptr);
std::unique_ptr<core::Pass> makeEmitPass(std::string_view name,
                                         std::span<const std::string_view> arguments,
                                         std::string& error);

} // namespace wolvrix::lib::transform::emit

#endif
