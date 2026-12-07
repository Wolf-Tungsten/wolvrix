#ifndef WOLVRIX_TRANSFORM_GRHSIM_EMIT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EMIT_HPP

#include "transform/grhsim-emit/shape.hpp"

namespace wolvrix::lib::transform::emit {

std::vector<std::string> verifyLocalPlan(const core::Graph& graph, const partition::Schedule& schedule,
                                        const partition::LocalPlan& plan, std::size_t threads);
std::vector<std::string> verifyShape(const core::Graph& graph,
                                     const partition::Schedule& schedule,
                                     const Shape& shape, std::size_t threads,
                                     const partition::LocalPlan* local = nullptr);
std::unique_ptr<core::Pass> makeEmitPass(std::string_view name,
                                         std::span<const std::string_view> arguments,
                                         std::string& error);

} // namespace wolvrix::lib::transform::emit

#endif
