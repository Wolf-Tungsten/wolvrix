#ifndef WOLVRIX_TRANSFORM_GRHSIM_EMIT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EMIT_HPP

#include "transform/grhsim-emit/shape.hpp"

namespace wolvrix::lib::transform::emit {

std::unique_ptr<core::Pass> makeEmitPass(std::string_view name,
                                         std::span<const std::string_view> arguments,
                                         std::string& error);

} // namespace wolvrix::lib::transform::emit

#endif
