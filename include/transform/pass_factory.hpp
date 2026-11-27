#ifndef WOLVRIX_TRANSFORM_PASS_FACTORY_HPP
#define WOLVRIX_TRANSFORM_PASS_FACTORY_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform {

std::string normalizePassName(std::string_view name);
std::vector<std::string> availableTransformPasses();
std::unique_ptr<core::Pass> makePass(std::string_view name, std::span<const std::string_view> args,
                                    std::string& error);

} // namespace wolvrix::lib::transform

#endif
