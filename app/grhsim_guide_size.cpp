#include "core/load.hpp"
#include "transform/grhsim-guide/size.hpp"

#include <cstddef>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {

namespace core = wolvrix::lib::core;
namespace guide = wolvrix::lib::transform::guide;

const core::Graph& selectGraph(const core::Design& design, std::string_view name)
{
    if (name.empty() && design.topGraphs().size() == 1) {
        name = design.topGraphs().front();
    }
    if (name.empty() && design.graphOrder().size() == 1) {
        name = design.graphOrder().front();
    }
    if (const auto* graph = design.findGraph(name)) {
        return *graph;
    }
    throw std::runtime_error("specify the name of the simplified top graph");
}

struct Coverage {
    std::size_t covered = 0;
    std::size_t unsupported = 0;
};

void writeSizes(const core::Graph& graph, const char* path)
{
    std::map<std::pair<std::string_view, std::size_t>, std::size_t> table;
    std::map<std::string_view, Coverage> coverage;
    std::size_t covered = 0;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        const auto name = core::toString(kind);
        const auto width = guide::emissionSizeWidth(graph, operation);
        auto& counts = coverage[name];
        if (const auto size = guide::estimateEmissionSize(kind, width)) {
            table.try_emplace(std::pair{name, width}, *size);
            ++counts.covered;
            ++covered;
        } else {
            ++counts.unsupported;
        }
    }

    auto output = std::ofstream(path);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << "kind\twidth\tsize\n";
    for (const auto& [key, size] : table) {
        const auto [kind, width] = key;
        output << kind << '\t' << width << '\t' << size << '\n';
    }
    output.close();

    std::size_t coveredKinds = 0;
    std::size_t fullyCoveredKinds = 0;
    for (const auto& [kind, counts] : coverage) {
        coveredKinds += counts.covered != 0;
        fullyCoveredKinds += counts.unsupported == 0;
    }
    std::cout << "operations=" << graph.operations().size() << " covered_operations=" << covered
              << " kinds=" << coverage.size() << " covered_kinds=" << coveredKinds
              << " fully_covered_kinds=" << fullyCoveredKinds << " table_rows=" << table.size()
              << "\nkind\tcovered\tunsupported\n";
    for (const auto& [kind, counts] : coverage) {
        std::cout << kind << '\t' << counts.covered << '\t' << counts.unsupported << '\n';
    }
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 3 && argc != 4) {
        std::cerr << "usage: grhsim-guide-size SIMPLIFY_JSON SIZE_TSV [GRAPH]\n";
        return 2;
    }
    try {
        const auto design = core::LoadJson().loadFile(argv[1]);
        writeSizes(selectGraph(design, argc == 4 ? argv[3] : ""), argv[2]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "grhsim-guide-size: " << error.what() << '\n';
        return 2;
    }
}
