#ifndef WOLVRIX_GRH_BINARY_HPP
#define WOLVRIX_GRH_BINARY_HPP

#include "core/wolvrix.hpp"

#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace wolvrix::lib::store
{
    // Detect the GRHB format family, including older versions.
    bool isBinaryGrh(std::string_view data) noexcept;

    // Plain designs use GRHB v2. GRHB v3 also stores SemanticTrees, ownership,
    // boundary uses and source bindings. Both versions can be read.
    // Empty topGraphs uses the design's marked tops. The file API writes to
    // the supplied path. Callers publishing checkpoints can rename on success.
    std::string serializeDesignBinary(const core::Design &design,
                                      std::span<const core::Graph *const> topGraphs = {});
    core::Design deserializeDesignBinary(std::string_view data);
    void storeDesignBinaryFile(const core::Design &design, const std::filesystem::path &path,
                               std::span<const core::Graph *const> topGraphs = {});
    core::Design loadDesignBinaryFile(const std::filesystem::path &path);
}

#endif
