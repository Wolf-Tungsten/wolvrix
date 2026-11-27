#include "core/store.hpp"
#include "dialect/grh/ops.hpp"
#include "core/wolvrix.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace wolvrix::lib::core;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[store_json_ir] " << message << '\n';
        return 1;
    }

    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream stream(path);
        if (!stream.is_open())
        {
            return {};
        }
        return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    }

} // namespace

#ifndef WOLF_SV_EMIT_ARTIFACT_DIR
#error "WOLF_SV_EMIT_ARTIFACT_DIR must be defined"
#endif

int main()
{
    ::wolvrix::lib::core::Design design;
    ::wolvrix::lib::core::Graph &graph = design.createGraph("demo_ir");

    const auto symA = graph.internSymbol("a");
    const auto symB = graph.internSymbol("b");
    const auto symSum = graph.internSymbol("sum");
    const auto symOut = graph.internSymbol("out");
    const auto symAdd = graph.internSymbol("add0");
    const auto symAssign = graph.internSymbol("assign0");

    const auto vA = graph.createValue(symA, 8, false);
    const auto vB = graph.createValue(symB, 8, false);
    const auto vSum = graph.createValue(symSum, 8, false);
    const auto vOut = graph.createValue(symOut, 8, false);

    graph.bindInputPort("a", vA);
    graph.bindInputPort("b", vB);
    graph.bindOutputPort("out", vOut);

    const auto opAdd = graph.createOperation(::wolvrix::lib::dialect::grh::op::add, symAdd);
    graph.addOperand(opAdd, vA);
    graph.addOperand(opAdd, vB);
    graph.addResult(opAdd, vSum);
    graph.setAttr(opAdd, "weights", AttributeValue(std::vector<int64_t>{1, 2}));

    const auto opAssign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, symAssign);
    graph.addOperand(opAssign, vSum);
    graph.addResult(opAssign, vOut);

    design.markAsTop(graph.symbol());

    StoreDiagnostics diagnostics;
    StoreJson emitter(&diagnostics);
    StoreOptions options;
    options.outputDir = std::string(WOLF_SV_EMIT_ARTIFACT_DIR);
    options.outputFilename = std::string("store_json_ir.json");

    StoreResult result = emitter.store(design, options);
    if (!result.success || diagnostics.hasError())
    {
        return fail("emit failed");
    }
    if (result.artifacts.empty())
    {
        return fail("emit produced no artifact");
    }

    const std::filesystem::path jsonPath = result.artifacts.front();
    const std::string jsonText = readFile(jsonPath);
    if (jsonText.find("\"vals\"") == std::string::npos || jsonText.find("\"ops\"") == std::string::npos)
    {
        return fail("Missing vals/ops in JSON output");
    }
    if (jsonText.find("\"tops\"") == std::string::npos || jsonText.find("\"demo_ir\"") == std::string::npos)
    {
        return fail("Missing tops or graph symbol in JSON output");
    }
    if (jsonText.find("\"attrs\"") == std::string::npos || jsonText.find("\"int[]\"") == std::string::npos)
    {
        return fail("Missing attribute payload in JSON output");
    }

    wolvrix::lib::core::Design parsed = wolvrix::lib::core::Design::fromJsonString(jsonText);
    if (!parsed.findGraph("demo_ir"))
    {
        return fail("Parsed design missing demo_ir graph");
    }

    return 0;
}
