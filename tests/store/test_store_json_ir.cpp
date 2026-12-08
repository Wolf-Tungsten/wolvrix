#include "core/store.hpp"
#include "core/grh.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace wolvrix::lib::store;
using namespace wolvrix::lib::grh;
namespace grh_ir = wolvrix::lib::grh;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[store_json_ir] " << message << '\n';
        return 1;
    }

    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream stream(path, std::ios::binary);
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
    grh_ir::Design design;
    grh_ir::Graph &graph = design.createGraph("demo_ir");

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

    const auto opAdd = graph.createOperation(wolvrix::lib::grh::OperationKind::kAdd, symAdd);
    graph.addOperand(opAdd, vA);
    graph.addOperand(opAdd, vB);
    graph.addResult(opAdd, vSum);
    graph.setAttr(opAdd, "weights", AttributeValue(std::vector<int64_t>{1, 2}));

    const auto opAssign = graph.createOperation(wolvrix::lib::grh::OperationKind::kAssign, symAssign);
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

    wolvrix::lib::grh::Design parsed = wolvrix::lib::grh::Design::fromJsonString(jsonText);
    if (!parsed.findGraph("demo_ir"))
    {
        return fail("Parsed design missing demo_ir graph");
    }

    // Comprehensive lossless binary .grhb round-trip parity test
    {
        grh_ir::Design rich;
        rich.addDeclaredSymbol(rich.internSymbol("global_decl_0"));
        rich.addDeclaredSymbol(rich.internSymbol("global_decl_1"));

        grh_ir::Graph &zGraph = rich.createGraph("z_top");
        grh_ir::Graph &aGraph = rich.createGraph("a_sub");
        rich.registerGraphAlias("z_alias", zGraph);
        rich.markAsTop("z_top");

        const auto declSym = zGraph.internSymbol("decl_only");
        const auto sIn = zGraph.internSymbol("in_logic");
        const auto sOut = zGraph.internSymbol("out_logic");
        const auto sReal = zGraph.internSymbol("v_real");
        const auto sStr = zGraph.internSymbol("v_str");
        const auto sIoIn = zGraph.internSymbol("io_in");
        const auto sIoOut = zGraph.internSymbol("io_out");
        const auto sIoOe = zGraph.internSymbol("io_oe");
        const auto sDead = zGraph.internSymbol("dead_val");
        zGraph.addDeclaredSymbol(declSym);
        zGraph.addDeclaredSymbol(sIn);

        const auto vIn = zGraph.createValue(sIn, 16, true, ValueType::Logic);
        const auto vOut = zGraph.createValue(sOut, 16, true, ValueType::Logic);
        const auto vReal = zGraph.createValue(sReal, 1, false, ValueType::Real);
        const auto vStr = zGraph.createValue(sStr, 1, false, ValueType::String);
        const auto vIoIn = zGraph.createValue(sIoIn, 4, false, ValueType::Logic);
        const auto vIoOut = zGraph.createValue(sIoOut, 4, false, ValueType::Logic);
        const auto vIoOe = zGraph.createValue(sIoOe, 1, false, ValueType::Logic);
        const auto vDead = zGraph.createValue(sDead, 8, false, ValueType::Logic);
        zGraph.setValueSrcLoc(vIn, SrcLoc{"top.sv", 10, 2, 10, 12, "rtl", "ingest", "port"});
        zGraph.setValueSrcLoc(vReal, SrcLoc{}); // empty SrcLoc -> normalized to nullopt
        zGraph.eraseValue(vDead); // tombstone test

        zGraph.bindInputPort("p_in", vIn);
        zGraph.bindOutputPort("p_out", vOut);
        zGraph.bindInoutPort("p_io", vIoIn, vIoOut, vIoOe);

        const auto opDead = zGraph.createOperation(OperationKind::kAssign, zGraph.internSymbol("dead_op"));
        zGraph.eraseOp(opDead);

        const auto opMain = zGraph.createOperation(OperationKind::kAssign, zGraph.internSymbol("op_main"));
        zGraph.addOperand(opMain, vIn);
        zGraph.addResult(opMain, vOut); // vOut intentionally has nullopt SrcLoc while opMain has SrcLoc!
        zGraph.setOpSrcLoc(opMain, SrcLoc{"top.sv", 20, 4, 21, 8, "gen", "simplify", "note"});
        zGraph.setAttr(opMain, "a_bool", AttributeValue(true));
        zGraph.setAttr(opMain, "b_int", AttributeValue(int64_t{-42}));
        zGraph.setAttr(opMain, "c_dbl", AttributeValue(3.25));
        zGraph.setAttr(opMain, "d_str", AttributeValue(std::string("hello_grhb")));
        zGraph.setAttr(opMain, "e_vbool", AttributeValue(std::vector<bool>{true, false, true, true, false, false, false, false, true}));
        zGraph.setAttr(opMain, "f_vint", AttributeValue(std::vector<int64_t>{-1, 0, 7, 9999999999LL}));
        zGraph.setAttr(opMain, "g_vdbl", AttributeValue(std::vector<double>{0.5, -1.25}));
        zGraph.setAttr(opMain, "h_vstr", AttributeValue(std::vector<std::string>{"", "foo", "bar"}));

        const auto subVal = aGraph.createValue(aGraph.internSymbol("sub_v"), 1, false);
        aGraph.bindInputPort("sub_in", subVal);
        aGraph.freeze(); // mixed frozen + unfrozen graphs

        StoreOptions jsonOpts;
        jsonOpts.outputDir = std::string(WOLF_SV_EMIT_ARTIFACT_DIR);
        jsonOpts.outputFilename = std::string("rich_ref.json");
        const auto refJsonOpt = emitter.storeToString(rich, jsonOpts);
        if (!refJsonOpt)
        {
            return fail("failed to serialize rich reference JSON");
        }
        const auto jsonRoundtrip = Design::fromJsonString(*refJsonOpt);
        const auto refAfterJson = emitter.storeToString(jsonRoundtrip, jsonOpts);
        if (!refAfterJson)
        {
            return fail("failed to re-serialize JSON roundtrip");
        }

        StoreOptions binOpts;
        binOpts.outputDir = std::string(WOLF_SV_EMIT_ARTIFACT_DIR);
        binOpts.outputFilename = std::string("rich_roundtrip.grhb");
        const StoreResult binRes = emitter.store(rich, binOpts);
        if (!binRes.success || binRes.artifacts.empty())
        {
            return fail("failed to store .grhb artifact");
        }
        const std::string binBytes = readFile(binRes.artifacts.front());
        if (binBytes.size() < 16 || binBytes[0] != '\x89' || binBytes.substr(1, 4) != "GRHB")
        {
            return fail("stored .grhb missing binary magic header");
        }
        const Design fromBin = Design::fromJsonString(binBytes);
        const auto jsonAfterBin = emitter.storeToString(fromBin, jsonOpts);
        if (!jsonAfterBin)
        {
            return fail("failed to serialize design loaded from .grhb");
        }
        if (*jsonAfterBin != *refAfterJson)
        {
            return fail("JSON mismatch after .grhb roundtrip");
        }

        // Verify truncated .grhb throws cleanly
        bool caughtTruncated = false;
        try
        {
            (void)Design::fromJsonString(std::string_view(binBytes).substr(0, binBytes.size() - 5));
        }
        catch (const std::exception &)
        {
            caughtTruncated = true;
        }
        if (!caughtTruncated)
        {
            return fail("truncated .grhb did not throw");
        }
    }

    return 0;
}
