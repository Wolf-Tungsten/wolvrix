#pragma once

#include "core/wolvrix.hpp"
#include <filesystem>
#include <string_view>

namespace wolvrix::lib::transform::emit {
void writeReconstruction(const core::Graph& graph, const std::filesystem::path& bindings,
                         const std::filesystem::path& output, std::string_view publicTop = {},
                         std::size_t threads = 1);
}
