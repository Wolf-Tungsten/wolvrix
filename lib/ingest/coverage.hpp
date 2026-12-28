#pragma once

#include "core/generation_options.hpp"
#include "core/wolvrix.hpp"

#include <cstdlib>
#include <fnmatch.h>
#include <string>
#include <string_view>

namespace wolvrix::lib::ingest {

inline std::string_view moduleCoverage(std::string_view module) {
    const char* kinds = core::generationOption("coverage");
    if (!kinds) return {};
    const char* filter = core::generationOption("coverage-modules");
    if (!filter) return kinds;
    std::string_view patterns(filter);
    while (!patterns.empty()) {
        const auto end = patterns.find('\n');
        if (!fnmatch(std::string(patterns.substr(0, end)).c_str(), std::string(module).c_str(), 0)) return kinds;
        if (end == patterns.npos) break;
        patterns.remove_prefix(end + 1);
    }
    return {};
}

inline void nameCoverageSite(core::Graph& graph, core::OperationId task) {
    // A named operation carries its instance path through hierarchy flattening.
    std::string symbol = "__grh_cov_site_" + std::to_string(task.index);
    while (graph.lookupSymbol(symbol).valid()) symbol += '_';
    graph.setOpSymbol(task, graph.internSymbol(symbol));
}

} // namespace wolvrix::lib::ingest
