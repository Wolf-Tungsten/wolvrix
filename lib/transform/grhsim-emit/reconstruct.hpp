#pragma once

#include "core/wolvrix.hpp"
#include <filesystem>

namespace wolvrix::lib::transform::emit {
void writeReconstruction(const core::Graph& graph, const std::filesystem::path& bindings,
                         const std::filesystem::path& output);
}
