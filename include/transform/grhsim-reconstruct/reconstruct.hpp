#pragma once

#include "core/transform.hpp"

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace wolvrix::lib::transform::reconstruct {

struct Statistics {
    std::size_t trailing = 0, leading = 0, isolated = 0, decoded = 0, broadcast = 0;
    std::size_t population = 0, packed = 0, selected = 0;
};

Statistics raiseIdioms(core::Graph& graph);
std::unique_ptr<core::Pass> makePass(std::string_view name, std::span<const std::string_view> args,
                                     std::string& error);

} // namespace wolvrix::lib::transform::reconstruct
