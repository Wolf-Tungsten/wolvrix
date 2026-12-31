#include "firrtl_emit_fixture.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/hier_flatten.hpp"

#include <set>

namespace {
using namespace firrtl_test;
void annotations() {
    auto result = read(std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "effects/annotations.fir", false);
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>());
    auto restored = roundTrip(*result.design); auto& graph = *restored.findGraph("top");
    const auto records = graph.metadata("firrtl.annotations"), external = graph.metadata("firrtl.pendingExternalAnnotations");
    require(records && std::get<std::vector<std::string>>(*records).size() == 6, "annotation whitelist lost module records");
    require(external && std::get<std::vector<std::string>>(*external).size() == 1, "external annotation binding payload lost");
    require(graph.declaredSymbols().size() == 2, "DontTouch targets were not anchored");
    run(restored, std::make_unique<tx::SimplifyPass>());
    require(graph.findValue("observed") && graph.findValue("packet__DOT__bytes"), "DontTouch declaration lost in simplify");
    valid(restored);
    const auto path = artifact("firrtl-fixtures") / "annotations-unknown.fir";
    std::ofstream(path) << "FIRRTL version 6.0.0\ncircuit top :%[[{\"class\":\"unknown.Init\",\"target\":\"~|top\"}]]\n  public module top :\n";
    result = read(path, false);
    require(!result.success() && diagnostics(result).find("unsupported FIRRTL annotation class") != std::string::npos, "unknown observable annotation accepted");
    const auto reject = [&](std::string_view json, std::string_view message) {
        std::ofstream(path) << "FIRRTL version 6.0.0\ncircuit top :%[[\n  " << json << "\n]]\n  public module top :\n    skip\n";
        auto result = read(path, false);
        require(!result.success() && !result.design && diagnostics(result).find(message) != std::string::npos, diagnostics(result));
        const auto& location = result.diagnostics.front().location;
        require(location && location->line == 3 && location->sourceLine.find("class") != std::string::npos,
                "annotation error does not point to its JSON record");
    };
    reject(R"JSON({"class":"circt.FullResetAnnotation","target":"~|top>missing","resetType":"async"})JSON", "not a module-level port, wire or node");
    reject(R"JSON({"class":"circt.FullResetAnnotation","target":"~|top>rst","resetType":"unknown"})JSON", "resetType 'sync' or 'async'");
    reject(R"JSON({"class":"sifive.enterprise.firrtl.FullAsyncResetAnnotation","target":"~|top>rst","resetType":"async"})JSON", "annotation fields");
    reject(R"JSON({"class":"circt.ExcludeFromFullResetAnnotation","target":"~|top>rst"})JSON", "module or instance target");
    reject(R"JSON({"class":"sifive.enterprise.firrtl.IgnoreFullAsyncResetAnnotation","target":"~|top>rst"})JSON", "module or instance target");
    reject(R"JSON({"class":"firrtl.passes.InlineAnnotation","target":"~|top","extra":"x"})JSON", "annotation fields");
    reject(R"JSON({"class":"firrtl.transforms.NoDedupAnnotation","target":"~|top>field"})JSON", "module target");
    reject(R"JSON({"class":"firrtl.passes.InlineAnnotation","target":"~|top|other"})JSON", "annotation target");
    reject(R"JSON({"class":"firrtl.passes.InlineAnnotation","target":"~wrong|top"})JSON", "another circuit");
    reject(R"JSON({"class":"firrtl.passes.InlineAnnotation","target":"~|missing"})JSON", "unknown module");
    reject(R"JSON({"class":"firrtl.passes.InlineAnnotation","target":"~|top","x":"\ud800"})JSON", "surrogate");

    const auto chisel = [&](std::string_view json) {
        std::ofstream(path) << "FIRRTL version 3.3.0\ncircuit top :%[[\n  " << json <<
            "\n]]\n  module top :\n    input state : UInt<2>\n    output result : UInt<2>\n    connect result, state\n";
        return read(path, false);
    };
    auto legacy = chisel(R"JSON(
        {"class":"chisel3.experimental.EnumAnnotations$EnumDefAnnotation","typeName":"State","definition":{"Idle":0,"Busy":1}},
        {"class":"chisel3.experimental.EnumAnnotations$EnumComponentAnnotation","target":"top.top.state","enumTypeName":"State"},
        {"class":"chisel3.experimental.EnumAnnotations$EnumVecAnnotation","target":"top.top.state","typeName":"State","fields":[["a","b"],["c"]]},
        {"class":"sifive.enterprise.firrtl.NestedPrefixModulesAnnotation","target":"~top|top","prefix":"chip_","inclusive":true},
        {"class":"firrtl.transforms.DontTouchAnnotation","target":"top.top.state"},
        {"class":"sifive.enterprise.firrtl.IgnoreFullAsyncResetAnnotation","target":"top.top"},
        {"class":"xiangshan.transforms.DisableAllPrintAnnotation"},
        {"class":"xiangshan.transforms.RemoveAssertAnnotation"}
    )JSON");
    require(legacy.success(), diagnostics(legacy));
    auto chiselDesign = roundTrip(*legacy.design);
    auto& chiselGraph = *chiselDesign.findGraph("top");
    const auto raw = chiselGraph.metadata("firrtl.annotations");
    require(raw && chiselGraph.declaredSymbols().size() == 1, "dotted DontTouch did not anchor its target");
    const auto& json = std::get<std::vector<std::string>>(*raw);
    require(json.size() == 8 && json[0].find("\"Busy\":1") != std::string::npos &&
            json[1].find("top.top.state") != std::string::npos && json[3].find("\"inclusive\":true") != std::string::npos,
            "Chisel annotations lost raw payload or order");
    require(json[6] == R"({"class":"xiangshan.transforms.DisableAllPrintAnnotation"})" &&
            json[7] == R"({"class":"xiangshan.transforms.RemoveAssertAnnotation"})",
            "XSAI release annotations did not round-trip as targetless records");
    for (const auto malformed : {
             R"JSON({"class":"xiangshan.transforms.DisableAllPrintAnnotation","target":"~top|top"})JSON",
             R"JSON({"class":"xiangshan.transforms.RemoveAssertAnnotation","extra":"x"})JSON",
             R"JSON({"class":"xiangshan.transforms.UnknownAnnotation"})JSON",
             R"JSON({"class":"firrtl.transforms.DontTouchAnnotation"})JSON",
             R"JSON({"class":"firrtl.passes.InlineAnnotation","target":"other.top"})JSON",
             R"JSON({"class":"firrtl.passes.InlineAnnotation","target":"top..state"})JSON",
             R"JSON({"class":"firrtl.passes.InlineAnnotation","target":"top.missing"})JSON",
             R"JSON({"class":"chisel3.experimental.EnumAnnotations$EnumDefAnnotation","typeName":"State","definition":{"Idle":false}})JSON",
             R"JSON({"class":"chisel3.experimental.EnumAnnotations$EnumDefAnnotation","typeName":"State","definition":{"Idle":0,"Idle":1}})JSON",
             R"JSON({"class":"chisel3.experimental.EnumAnnotations$EnumVecAnnotation","target":"top.top.state","typeName":"State","fields":[0]})JSON",
             R"JSON({"class":"sifive.enterprise.firrtl.NestedPrefixModulesAnnotation","target":"~top|top","prefix":"chip_","inclusive":"true"})JSON"}) {
        auto invalid = chisel(malformed);
        require(!invalid.success() && !invalid.design, "invalid Chisel annotation accepted");
    }

    const std::string zeroWidth = R"FIR(FIRRTL version 6.0.0
circuit top :%[[
  {"class":"firrtl.transforms.DontTouchAnnotation","target":"~|top>packet.mask"},
  {"class":"firrtl.transforms.DontTouchAnnotation","target":"~|top>empty[1]"}
]]
  public module top :
    input packet : {mask : UInt<0>, data : UInt<8>}
    output y : UInt<8>
    wire empty : UInt<0>[2]
    connect y, packet.data
)FIR";
    std::ofstream(path) << zeroWidth;
    result = read(path, false); require(result.success(), diagnostics(result));
    restored = roundTrip(*result.design);
    auto& zeroGraph = *restored.findGraph("top");
    require(zeroGraph.declaredSymbols().empty() && !zeroGraph.findValue("packet__DOT__mask") && !zeroGraph.findValue("empty"),
        "zero-width DontTouch created a fake executable carrier");
    require(std::get<std::vector<std::string>>(*zeroGraph.metadata("firrtl.annotations")).size() == 2,
        "zero-width DontTouch annotation was dropped");
    valid(restored);
    auto missing = zeroWidth;
    missing.replace(missing.find("packet.mask"), std::string("packet.mask").size(), "packet.missing");
    std::ofstream(path) << missing;
    result = read(path, false);
    require(!result.success() && diagnostics(result).find("DontTouch target cannot be resolved") != std::string::npos,
        "zero-width target handling accepted an unknown field");

    std::ofstream(path) << R"FIR(FIRRTL version 6.0.0
circuit top :%[[
  {"class":"firrtl.transforms.DontTouchAnnotation","target":"~|top>state"},
  {"class":"firrtl.transforms.DontTouchAnnotation","target":"~|top>packet"}
]]
  public module top :
    input clock : Clock
    input reset : Reset
    input a : UInt<3>
    regreset state : UInt<3>, clock, reset, UInt<3>(0)
    reg packet : {tag : UInt<3>, bytes : UInt<8>[2]}, clock
    connect state, a
    connect packet.tag, a
    connect packet.bytes[0], UInt<8>(1)
    connect packet.bytes[1], UInt<8>(2)
)FIR";
    result = read(path, false); require(result.success(), diagnostics(result));
    restored = roundTrip(*result.design);
    run(restored, std::make_unique<tx::SimplifyPass>());
    const auto& stateGraph = *restored.findGraph("top");
    for (const auto& name : {"state", "packet__DOT__tag", "packet__DOT__bytes"}) {
        const auto state = stateGraph.findOperation(name);
        require(state && stateGraph.getOperation(state).kind() == ::wolvrix::lib::dialect::grh::op::registerDecl,
            "DontTouch did not preserve the register declaration");
    }
    valid(restored);

    std::ofstream(path) << R"FIR(FIRRTL version 6.0.0
circuit top :%[[
  {"class":"firrtl.transforms.DontTouchAnnotation","target":"~|top>storage"}
]]
  public module top :
    cmem storage : {tag : UInt<3>, bytes : UInt<8>[2]}[4]
    cmem storageExtra : UInt<8>[4]
)FIR";
    result = read(path, false); require(result.success(), diagnostics(result));
    restored = roundTrip(*result.design);
    auto& memoryGraph = *restored.findGraph("top");
    require(memoryGraph.declaredSymbols().size() == 2,
        "memory DontTouch did not anchor exactly the aggregate memory leaves");
    for (const auto symbol : memoryGraph.declaredSymbols()) {
        const auto state = memoryGraph.findOperation(memoryGraph.symbolText(symbol));
        require(state && memoryGraph.getOperation(state).attr("firrtl.memory") == std::optional<::wolvrix::lib::core::AttributeValue>(std::string("storage")),
            "memory DontTouch anchored an unrelated declaration");
    }
    run(restored, std::make_unique<tx::SimplifyPass>());
    for (const auto symbol : memoryGraph.declaredSymbols())
        require(memoryGraph.findOperation(memoryGraph.symbolText(symbol)).valid(), "memory DontTouch declaration lost in simplify");
    valid(restored);
}
void probes(const std::filesystem::path& output) {
    auto result = unannotatedText("probe-aggregate", R"FIR(    input en : UInt<1>
    input a : {x : UInt<8>, y : UInt<4>[2]}
    output exposed : Probe<{x : UInt<8>, y : UInt<4>[2]}>
    output indexed : Probe<UInt<8>>[2]
    output y : UInt<16>
    output selected : UInt<4>
    wire local : Probe<{x : UInt<8>, y : UInt<4>[2]}>
    when en :
      define exposed = probe(a)
    define local = exposed
    define indexed[0] = probe(a.x)
    define indexed[1] = probe(a.x)
    invalidate exposed
    invalidate indexed
    invalidate local
    node observed = read(local)
    node first = read(indexed[0])
    connect y, cat(observed.x, cat(observed.y[1], observed.y[0]))
    connect selected, read(local).y[en]
)FIR");
    require(result.success(), diagnostics(result));
    const auto& signature = result.modules.front();
    const auto exposed = std::find_if(signature.ports.begin(), signature.ports.end(), [](const auto& port) { return port.name == "exposed__DOT__x"; });
    require(exposed != signature.ports.end() && exposed->sourceType == "Probe<UInt>" && exposed->requiresTypeResolution,
            "lowered Probe interface lost its pending ABI distinction");
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    firrtl_test::Oracle oracle(*restored.findGraph("top"));
    for (const auto en : {0, 1}) {
        require(oracle.output("y", {{"en", en}, {"a__DOT__x", 65}, {"a__DOT__y", 0xba}}) == 0x41ba, "aggregate probe or unconditional define mismatch");
        require(oracle.output("selected", {{"en", en}, {"a__DOT__x", 65}, {"a__DOT__y", 0xba}}) == 10 + en,
                "dynamic index after probe read mismatch");
    }
    generate(restored, output / "probes", R"CPP(#include "model/grhsim_top.hpp"
#include <stdexcept>
int main(){for(int i=0;i<3;++i){GrhSIM_top m;m.init();m.en=0;m.a__DOT__x=65;m.a__DOT__y[0]=10;m.a__DOT__y[1]=11;m.eval();if(m.y!=0x41ba||m.indexed[0]!=65||m.indexed[1]!=65)throw std::runtime_error("compiled probe mismatch");}}
)CPP");
    error("probe-duplicate", "    input a : UInt<8>\n    wire p : Probe<UInt<8>>\n    define p = probe(a)\n    define p = probe(a)\n", "multiple definitions");
    error("probe-undefined", "    wire p : Probe<UInt<8>>\n", "not fully initialized");
    error("probe-connect", "    input a : UInt<8>\n    wire p : Probe<UInt<8>>\n    connect p, probe(a)\n", "probes require define");
    error("probe-aggregate-connect", "    input a : {p : Probe<UInt<8>>}\n    output b : {p : Probe<UInt<8>>}\n    connect b, a\n", "probes require define");
    error("probe-vector-connect", "    input a : Probe<UInt<8>>[2]\n    output b : Probe<UInt<8>>[2]\n    connect b, a\n", "probes require define");
    error("probe-invalidate-undefined", "    wire p : Probe<UInt<8>>\n    invalidate p\n", "not fully initialized");
}
void nodePruning() {
    const auto path = artifact("firrtl-fixtures") / "prune-nodes.fir";
    std::ofstream(path) << R"FIR(FIRRTL version 6.0.0
circuit top :%[[{"class":"firrtl.transforms.DontTouchAnnotation","target":"~|top>anchor"}]]
  layer Verification, bind :
    layer Assert, inline :
  module child :
    input in : UInt<8>
    output out : UInt<8>
    node inverted = not(in)
    connect out, inverted
  public module top :
    input clk : Clock
    input data : UInt<8>
    output out : UInt<8>
    output readback : UInt<8>
    node address = bits(data, 2, 2)
    cmem storage : UInt<8>[2]
    write mport writer = storage[address], clk
    connect writer, data
    read mport reader = storage[address], clk
    connect readback, reader
    node dead = not(data)
    node unused = not(dead)
    wire discarded : UInt<8>
    connect discarded, xor(data, UInt<8>(3))
    node observed = bits(data, 0, 0)
    node check = not(observed)
    node kept = not(data)
    node anchor = not(kept)
    node clockAlias = clk
    reg state : UInt<8>, clockAlias
    node gate = bits(data, 1, 1)
    when gate :
      connect state, data
    node alias = state
    node result = not(alias)
    inst unit of child
    connect unit.in, result
    connect out, unit.out
    layerblock Verification :
      layerblock Assert :
        assert(clk, check, UInt<1>(1), "check")
)FIR";
    for (const auto threads : {1, 4}) {
        for (const auto mode : {"raw", "prune", "assert", "trace", "coverage", "semantic"}) {
            const std::string_view selection = mode;
            ingest::IngestRequest request;
            request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "fixture"});
            request.firrtl.nodeAnnotations = selection == "semantic";
            request.firrtl.lowerThreads = threads;
            std::string error;
            if (selection != "raw") require(request.generation.parse("-gen-ingest-prune-nodes=1", error), error);
            if (selection == "trace") require(request.generation.parse("-gen-nets=*", error), error);
            if (selection == "coverage") require(request.generation.parse("-gen-coverage=branch", error), error);
            if (selection == "assert") request.firrtl.enabledLayers = {"Verification.Assert"};
            auto result = ingest::readSources(request);
            require(result.success(), diagnostics(result));
            const auto& graph = *result.design->findGraph("top");
            const bool prune = selection == "prune" || selection == "assert";
            require(bool(result.design->findGraph("child")->findValue("inverted")), "lost child output dependency");
            for (const auto name : {"kept", "anchor", "clockAlias", "gate", "result", "address"})
                require(bool(graph.findValue(name)), "observable dependency lost");
            for (const auto name : {"unused", "dead"})
                require(bool(graph.findValue(name)) == !prune, "dead node pruning changed observability");
            for (const auto name : {"observed", "check"})
                require(bool(graph.findValue(name)) == (selection != "prune"), "wrong assertion cone");
            valid(*result.design);
            if (prune) {
                require(graph.findValue("alias") && graph.findValue("discarded"), "strict lowering lost a driver");
                constexpr std::string_view arguments[]{"-all-graphs", "-prune-local"};
                runPass(*result.design, {.keepDeclaredSymbols = false}, "grhsim-simplify-two-state-map", arguments, true);
                require(!graph.findValue("discarded") && graph.findValue("anchor") && graph.findValue("result"),
                        "local pruning must preserve DontTouch and instance input drivers");
                require(count(graph, ::wolvrix::lib::dialect::grh::op::systemTask) == (selection == "assert"),
                        "local pruning lost an enabled effect");
            }
        }
    }
    std::ofstream(path) << R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input data : UInt<8>
    node unused = bits(data, 8, 0)
)FIR";
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "fixture"});
    request.firrtl.nodeAnnotations = false;
    request.firrtl.lowerThreads = 4;
    std::string error;
    require(request.generation.parse("-gen-ingest-prune-nodes=1", error), error);
    const auto invalid = ingest::readSources(request);
    require(!invalid.success() && diagnostics(invalid).find("bits range") != std::string::npos,
            "dead nodes must still receive strict width checks");
}
void forwardedProbes() {
    const auto path = artifact("firrtl-fixtures") / "forwarded-probes.fir";
    std::ofstream(path) << R"FIR(FIRRTL version 4.0.0
circuit top :%[[{"class":"firrtl.transforms.DontTouchAnnotation","target":"~|top>observed"}]]
  layer Verification, bind :
    layer Assert, bind :
    layer Debug, bind :
      layer DiffTest, bind :
  module Leaf :
    input data : UInt<8>
    output p : Probe<UInt, Verification.Debug.DiffTest>
    layerblock Verification :
      layerblock Debug :
        layerblock DiffTest :
          define p = probe(data)
  module Mid :
    input data : UInt<8>
    output p : Probe<UInt, Verification.Debug.DiffTest>
    inst child of Leaf
    connect child.data, data
    define p = child.p
  public module top :
    input data : UInt<8>
    output y : UInt<8>
    inst mid of Mid
    connect mid.data, data
    connect y, data
    layerblock Verification :
      layerblock Assert :
        node check = eq(data, data)
      layerblock Debug :
        layerblock DiffTest :
          node observed = read(mid.p)
)FIR";
    for (std::string_view selection : {"", "Verification.Assert", "Verification.Debug.DiffTest", "Verification.*"}) {
        ingest::IngestRequest request;
        request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "fixture"});
        request.firrtl.nodeAnnotations = false;
        if (!selection.empty()) request.firrtl.enabledLayers.emplace_back(selection);
        auto result = ingest::readSources(request);
        require(result.success(), diagnostics(result));
        run(*result.design, std::make_unique<tx::GrhVerifyPass>());
        valid(*result.design);
        const bool debug = selection == "Verification.Debug.DiffTest" || selection == "Verification.*";
        for (const auto name : {"Leaf", "Mid"}) {
            const auto* graph = result.design->findGraph(name);
            require(graph && graph->outputPorts().size() == (debug ? 1 : 0), "wrong forwarded probe port count");
            if (debug) require(graph->valueWidth(graph->outputPorts()[0].value) == 8, "wrong inferred probe width");
        }
        const auto& top = *result.design->findGraph("top");
        require(bool(top.findValue("observed")) == debug, "wrong forwarded probe visibility");
        require(top.declaredSymbols().size() == (debug ? 1 : 0), "wrong DontTouch anchor count");
        require(std::get<std::vector<std::string>>(*top.metadata("firrtl.annotations")).size() == 1,
                "layer selection lost the DontTouch annotation");
        require(bool(top.findValue("check")) == (selection == "Verification.Assert" || selection == "Verification.*"),
                "wrong sibling layer visibility");
    }
}
void layers(const std::filesystem::path& output) {
    const auto path = artifact("firrtl-fixtures") / "effects-layers.fir";
    std::ofstream(path) << R"FIR(FIRRTL version 6.0.0
circuit top :
  layer Verification, bind :
    layer Assert, inline :
  public module top :
    input clk : Clock
    input en : UInt<1>
    input data : UInt<8>
    output p : Probe<UInt<8>, Verification.Assert>
    output y : UInt<8>
    connect y, data
    layerblock Verification :
      layerblock Assert :
        define p = probe(data)
        node observed = read(p)
        printf(clk, en, "layer:%d\n", observed)
)FIR";
    for (const bool enabled : {false, true}) {
        ingest::IngestRequest request;
        request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "fixture"});
        request.firrtl.nodeAnnotations = false;
        if (enabled) request.firrtl.enabledLayers = {"Verification.Assert"};
        auto result = ingest::readSources(request); require(result.success(), diagnostics(result));
        run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
        require(count(*result.design->findGraph("top"), ::wolvrix::lib::dialect::grh::op::systemTask) == (enabled ? 1 : 0), "layer selection changed effect count");
        auto restored = roundTrip(*result.design); valid(restored);
        require(restored.findGraph("top")->metadata("firrtl.enabledLayers") == ::wolvrix::lib::core::AttributeValue(request.firrtl.enabledLayers), "layer configuration lost");
        if (enabled) generate(restored, output / "layers", R"CPP(#include "model/grhsim_top.hpp"
#include <iostream>
#include <sstream>
#include <stdexcept>
int main(){std::ostringstream s;auto* old=std::cerr.rdbuf(s.rdbuf());GrhSIM_top m;m.init();m.clk=0;m.en=1;m.data=42;m.eval();m.clk=1;m.eval();m.eval();std::cerr.rdbuf(old);if(s.str()!="layer:42\n"||m.p!=42)throw std::runtime_error("layer compiled mismatch");}
)CPP");
    }
    const auto check = [&](std::string_view name, std::string_view body, std::vector<std::string> enabled, std::string_view message) {
        const auto path = artifact("firrtl-fixtures") / ("layer-" + std::string(name) + ".fir");
        std::ofstream(path) << "FIRRTL version 6.0.0\ncircuit top :\n  layer A, bind :\n    layer B, inline :\n  public module top :\n" << body;
        ingest::IngestRequest request;
        request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "fixture"});
        request.firrtl.enabledLayers = std::move(enabled);
        request.firrtl.nodeAnnotations = false;
        auto result = ingest::readSources(request);
        if (message.empty()) {
            require(result.success(), diagnostics(result)); valid(*result.design);
        } else {
            require(!result.success() && !result.design && diagnostics(result).find(message) != std::string::npos,
                    std::string(name) + ": " + diagnostics(result));
            require(result.diagnostics.front().location && result.diagnostics.front().location->line, "layer diagnostic has no source location");
        }
    };
    check("unknown", "    skip\n", {"missing"}, "unknown enabled");
    check("unknown-subtree", "    skip\n", {"A.C.*"}, "unknown enabled");
    check("inactive-unsized", "    output p : Probe<UInt, A>\n    skip\n", {}, "");
    check("active-unsized", "    output p : Probe<UInt, A>\n    skip\n", {"A"}, "width");
    check("inactive-read", "    input p : Probe<UInt<1>, A>\n    output y : UInt<1>\n    connect y, read(p)\n", {}, "probe color is not enabled");
    check("inactive-source", "    input p : Probe<UInt<1>, A>\n    output q : Probe<UInt<1>>\n    define q = p\n", {}, "disabled source color");
    check("inactive-destination", "    input a : UInt<1>\n    output p : Probe<UInt<1>, A.B>\n    layerblock A :\n      define p = probe(a)\n", {"A"}, "definition color is not enabled");
    check("empty-block", "    output y : UInt<1>\n    layerblock A :\n      layerblock B :\n    connect y, UInt<1>(1)\n", {"A.*"}, "");
    check("outside-write", "    output y : UInt<1>\n    connect y, UInt<1>(0)\n    layerblock A :\n      connect y, UInt<1>(1)\n", {"A"}, "outside its layer");
    check("outside-read", "    input p : Probe<UInt<1>, A>\n    output y : UInt<1>\n    connect y, read(p)\n", {"A"}, "outside its layer color");
    check("wrong-color", "    input a : UInt<1>\n    output p : Probe<UInt<1>, A>\n    layerblock A :\n      layerblock B :\n        define p = probe(a)\n", {"A.B"}, "same layer color");
    check("duplicate", "    input a : UInt<1>\n    output p : Probe<UInt<1>, A>\n    layerblock A :\n      define p = probe(a)\n    layerblock A :\n      define p = probe(a)\n", {"A"}, "multiple definitions");
    check("nested-local", "    input a : UInt<1>\n    output p : Probe<UInt<1>, A.B>\n    layerblock A :\n      wire local : Probe<UInt<1>>\n      define local = probe(a)\n      node observed = read(local)\n      layerblock B :\n        define p = probe(observed)\n", {"A.B"}, "");
    check("wrong-nesting", "    layerblock B :\n      skip\n", {"A.B"}, "incorrectly nested");
}
void ordered(const std::filesystem::path& output) {
    auto result = read(std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "effects/ordered.fir", false);
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    std::size_t tasks = 0;
    std::set<std::string> statementKinds;
    for (const auto op : restored.findGraph("top")->operations()) {
        const auto* graph = restored.findGraph("top");
        if (graph->opKind(op) != ::wolvrix::lib::dialect::grh::op::systemTask) continue;
        ++tasks;
        const auto kind = graph->getOperation(op).attr("firrtl.statementKind");
        if (kind) statementKinds.emplace(std::get<std::string>(*kind));
    }
    require(tasks == 6, "effects lost during JSON round trip");
    require(statementKinds == std::set<std::string>{"assert", "assume", "cover", "intrinsic"},
        "FIRRTL effect source statement kinds were not preserved");
    generate(restored, output / "ordered", R"CPP(#include "model/grhsim_top.hpp"
#include <iostream>
#include <sstream>
#include <stdexcept>
int main() {
    for (int epoch = 0; epoch < 3; ++epoch) {
        std::ostringstream trace, hits;
        auto* previous = std::cerr.rdbuf(trace.rdbuf());
        auto* previousOut = std::cout.rdbuf(hits.rdbuf());
        GrhSIM_top m; m.init(); m.clk=0; m.en=0; m.gate=0; m.data=65; m.eval();
        m.clk=1; m.eval(); m.eval();
        m.en=1; m.data=66; m.eval();
        if (!trace.str().empty()) throw std::runtime_error("effect without rising edge");
        m.clk=0; m.eval(); m.clk=1; m.eval(); m.eval();
        m.clk=0; m.gate=1; m.data=67; m.eval(); m.clk=1; m.eval();
        m.clk=0; m.en=0; m.eval(); m.clk=1; m.eval();
        std::cerr.rdbuf(previous);
        std::cout.rdbuf(previousOut);
        if (hits.str() != "C%literal{{comment}}\n") throw std::runtime_error("unexpected stdout: " + hits.str());
        const std::string expected = "A:65/41/101/A/%\nA:66/42/101/B/%\nB:66\n";
        if (trace.str() != expected) throw std::runtime_error("effect sampling/order/count: " + trace.str());
    }
}
)CPP");
}
void sourceLines() {
    auto result = read(std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "effects/source_lines.fir");
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    const auto check = [](const ::wolvrix::lib::core::Graph& graph) {
        std::map<std::string, int64_t> lines;
        for (const auto op : graph.operations()) {
            if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::systemTask) continue;
            const auto kind = graph.getOperation(op).attr("firrtl.effectKind");
            const auto line = graph.getOperation(op).attr("firrtl.line");
            require(kind && line, "FIRRTL effect source line attribute missing");
            const auto operands = graph.opOperands(op);
            const auto boundaryUses = graph.semanticBoundaryUsesForOperation(op);
            require(!operands.empty() && std::any_of(boundaryUses.begin(), boundaryUses.end(), [&](const auto& use) {
                return use.kind == "clock" && use.value == operands.back() &&
                    use.operandIndex == operands.size() - 1;
            }), "SystemTask clock boundary must name its live operand slot");
            lines.emplace(std::get<std::string>(*kind), std::get<int64_t>(*line));
        }
        require(lines == std::map<std::string, int64_t>{{"printf", 7}, {"assert", 8}, {"stop", 9}},
                "FIRRTL effect source line does not match the statement line");
    };
    check(*result.design->findGraph("top"));
    auto restored = roundTrip(*result.design);
    check(*restored.findGraph("top"));
    valid(restored);
}
void terminal(const std::filesystem::path& output, std::string_view name, std::string_view command, int code, std::string_view stderrText) {
    std::string body = "    input clk : Clock\n    input en : UInt<1>\n    input data : UInt<8>\n    printf(clk, en, \"before\\n\")\n    ";
    body += command; body += "\n    printf(clk, en, \"after\\n\")\n";
    auto result = unannotatedText(name, body); require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    const auto path = output / name;
    generate(*result.design, path, R"CPP(#include "model/grhsim_top.hpp"
int main(){GrhSIM_top m;m.init();m.clk=0;m.en=0;m.data=9;m.eval();m.clk=1;m.eval();m.en=1;m.eval();m.clk=0;m.eval();m.clk=1;m.eval();return 99;}
)CPP");
    std::ofstream(path / "expected.err") << "before\n" << stderrText;
    std::ofstream(path / "check.mk") << ".PHONY: check\ncheck:\n\t@set -eu; status=0; ./driver > actual.out 2> actual.err || status=$$?; test $$status -eq " << code
        << "; test ! -s actual.out; cmp expected.err actual.err\n";
}
void fullReset(const std::filesystem::path& output) {
    const auto path = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "effects/full_reset.fir";
    auto result = read(path, false);
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "fixture"});
    request.firrtl.lowerThreads = 4;
    std::string parseError;
    require(request.generation.parse("-gen-ingest-prune-nodes=1", parseError), parseError);
    auto pruned = ingest::readSources(request);
    require(pruned.success(), diagnostics(pruned));
    run(*pruned.design, std::make_unique<tx::GrhVerifyPass>());
    ::wolvrix::lib::core::SessionStore session;
    pass(*result.design, session, "hier-flatten");
    generate(*result.design, output / "full-reset", R"CPP(#include "model/grhsim_top.hpp"
#include <stdexcept>
int main() {
    auto ok = [](bool c, const char* m) { if (!c) throw std::runtime_error(m); };
    GrhSIM_top m; m.init();
    m.clk = 0; m.arst1 = 0; m.arst2 = 0; m.srst = 0; m.srst2 = 0; m.d = 0xab; m.eval();
    m.clk = 1; m.eval(); m.clk = 0; m.eval();
    ok(m.arb1 == 3 && m.arb2 == 2 && m.agg == 0xab && m.fold == 0xab && m.keep_a == 0xab &&
       m.sh_in == 0xab && m.sh_skip == 0xab && m.sh_out == 0xab && m.excl == 0xab &&
       m.ign == 0xab && m.sync_c == 0xab && m.keep_s == 0xab, "load");
    m.arst1 = 1; m.eval();
    ok(m.arb1 == 0 && m.arb2 == 2 && m.agg == 0 && m.fold == 0 && m.keep_a == 0xab &&
       m.sh_in == 0 && m.sh_skip == 0xab && m.sh_out == 0xab && m.excl == 0xab && m.ign == 0xab, "arst1");
    m.arst1 = 0; m.arst2 = 1; m.eval();
    ok(m.arb2 == 0 && m.keep_a == 9, "arst2");
    m.arst2 = 0; m.srst = 1; m.eval();
    ok(m.sync_c == 0xab && m.keep_s == 0xab, "sync async-edge");
    m.clk = 1; m.eval(); m.clk = 0; m.eval();
    ok(m.sync_c == 0 && m.keep_s == 0xab && m.fold == 5, "srst");
    m.srst = 0; m.srst2 = 1; m.eval(); m.clk = 1; m.eval(); m.clk = 0; m.eval();
    ok(m.keep_s == 11, "srst2");
}
)CPP");
    const auto fail = [&](std::string_view name, std::string_view annos, std::string_view body, std::string_view expected) {
        const auto bad = artifact("firrtl-fixtures") / ("full-reset-" + std::string(name) + ".fir");
        std::ofstream(bad) << "FIRRTL version 6.0.0\ncircuit top :%[[\n" << annos << "\n]]\n" << body;
        auto res = read(bad, false);
        require(!res.success() && !res.design && diagnostics(res).find(expected) != std::string::npos,
                std::string(name) + ": " + diagnostics(res));
    };
    fail("conflict-exclude",
         R"({"class":"circt.FullResetAnnotation","target":"~|top>r","resetType":"async"},{"class":"circt.ExcludeFromFullResetAnnotation","target":"~|top"})",
         "  public module top :\n    input clk : Clock\n    input r : AsyncReset\n    reg x : UInt<4>, clk\n",
         "conflicting FullResetAnnotation and ExcludeFromFullResetAnnotation");
    fail("conflict-domains",
         R"({"class":"circt.FullResetAnnotation","target":"~|A>r","resetType":"async"},{"class":"circt.FullResetAnnotation","target":"~|S>r","resetType":"sync"})",
         "  module Sh :\n    input clk : Clock\n    reg x : UInt<4>, clk\n"
         "  module A :\n    input clk : Clock\n    input r : AsyncReset\n    inst s of Sh\n    connect s.clk, clk\n"
         "  module S :\n    input clk : Clock\n    input r : UInt<1>\n    inst s of Sh\n    connect s.clk, clk\n"
         "  public module top :\n    input clk : Clock\n    input ar : AsyncReset\n    input sr : UInt<1>\n"
         "    inst a of A\n    connect a.clk, clk\n    connect a.r, ar\n"
         "    inst s of S\n    connect s.clk, clk\n    connect s.r, sr\n",
         "both synchronous and asynchronous full-reset domains");
    fail("reg-target", R"({"class":"circt.FullResetAnnotation","target":"~|top>x","resetType":"sync"})",
         "  public module top :\n    input clk : Clock\n    reg x : UInt<1>, clk\n",
         "module-level port, wire or node");
    fail("wide-sync", R"({"class":"circt.FullResetAnnotation","target":"~|top>w","resetType":"sync"})",
         "  public module top :\n    input w : UInt<2>\n    skip\n",
         "one-bit UInt");
}
void hierarchicalModuleName(const std::filesystem::path& output) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl,
                               std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "effects/hier_module_name.fir",
                               "fixture"});
    request.firrtl.nodeAnnotations = false;
    request.firrtl.enabledLayers = {"Verification.Assert", "Diag"};
    auto result = ingest::readSources(request);
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>());
    run(*result.design, std::make_unique<tx::HierFlattenPass>());
    run(*result.design, std::make_unique<tx::GrhVerifyPass>());
    auto restored = roundTrip(*result.design);
    valid(restored);

    const std::string leafFmt = "LEAF@%m lit={{HierarchicalModuleName}} bs=\\%m d=%0d x=%0h\n";
    const auto& graph = *restored.findGraph("top");
    std::map<std::string, std::set<std::string>> scopes;
    for (const auto op : graph.operations()) {
        if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::systemTask) continue;
        const auto args = graph.opOperands(op);
        const auto fmtVal = graph.valueType(args[1]) == ::wolvrix::lib::core::ValueType::String ? args[1] : args[2];
        const auto fmt = std::get<std::string>(*graph.getOperation(graph.valueDef(fmtVal)).attr("constValue"));
        const auto scopeAttr = graph.getOperation(op).attr(::wolvrix::lib::dialect::grh::kHierScope);
        scopes[fmt].insert(scopeAttr ? std::get<std::string>(*scopeAttr) : "");
    }
    const std::set<std::string> leaves{"m0.u0", "m0.u1", "m1.u0", "m1.u1"}, mids{"m0", "m1"}, mons{"m0.mon", "m1.mon"};
    require(scopes == (std::map<std::string, std::set<std::string>>{
                {"PLAIN=%d\n", {""}}, {"TOP@%m\n", {""}}, {"TOP_DIAG@%m\n", {""}},
                {leafFmt, leaves}, {"LAYER@%m v=%d\n", leaves}, {"FATAL@%m code=%d", leaves},
                {"MID@%m\n", mids}, {"MON@%m\n", mons}}),
            "flattened hierScope map mismatch");

    const auto dir = output / "hier-module-name";
    generate(restored, dir, R"CPP(#include "model/grhsim_top.hpp"
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
static std::set<std::string> runOnce(const char* scope) {
    std::ostringstream err; auto* old = std::cerr.rdbuf(err.rdbuf());
    GrhSIM_top::RuntimeOptions opt; if (scope) opt.instancePath = scope;
    auto m = scope ? std::make_unique<GrhSIM_top>(opt) : std::make_unique<GrhSIM_top>();
    m->init(); m->clk = 0; m->en = 1; m->fail = 0; m->data = 42; m->eval(); m->clk = 1; m->eval(); m->eval();
    std::cerr.rdbuf(old);
    std::set<std::string> lines; std::istringstream in(err.str());
    for (std::string line; std::getline(in, line);) lines.insert(line);
    return lines;
}
int main(int argc, char**) {
    if (argc > 1) { GrhSIM_top m; m.init(); m.clk = 0; m.en = 0; m.fail = 1; m.data = 42; m.eval(); m.clk = 1; m.eval(); return 99; }
    for (const char* root : {static_cast<const char*>(nullptr), "tb.dut"}) {
        const std::string p = root ? root : "top";
        std::set<std::string> expected{"TOP@" + p, "TOP_DIAG@" + p, "PLAIN=42", "MID@" + p + ".m0", "MID@" + p + ".m1", "MON@" + p + ".m0.mon", "MON@" + p + ".m1.mon"};
        for (const std::string s : {".m0.u0", ".m0.u1", ".m1.u0", ".m1.u1"}) {
            expected.insert("LEAF@" + p + s + " lit={{HierarchicalModuleName}} bs=\\" + p + s + " d=42 x=2a");
            expected.insert("LAYER@" + p + s + " v=42");
        }
        if (runOnce(root) != expected) throw std::runtime_error("HierarchicalModuleName mismatch for " + p);
    }
}
)CPP");
    std::ofstream(dir / "expected.err") << "[fatal] FATAL@top.m1.u1 code=42\n";
    std::ofstream(dir / "check.mk") << ".PHONY: check\ncheck:\n\t@set -eu; ./driver; status=0; ./driver fail > actual.out 2> actual.err || status=$$?; test $$status -eq 1; test ! -s actual.out; cmp expected.err actual.err\n";

    std::set<uint32_t> leafFormats;
    std::size_t leafCount = 0;
    const auto& simplified = *restored.findGraph("top");
    for (const auto op : simplified.operations()) {
        if (simplified.opKind(op) != ::wolvrix::lib::dialect::grhsim::op::systemTask) continue;
        const auto args = simplified.opOperands(op);
        if (args.size() < 3) continue;
        const auto def = simplified.valueDef(args[2]);
        const auto attr = def.valid() ? simplified.getOperation(def).attr("constValue") : std::nullopt;
        if (attr && std::get<std::string>(*attr) == leafFmt) { leafFormats.insert(args[2].index); ++leafCount; }
    }
    require(leafCount == 4 && leafFormats.size() == 1, "identical %m format strings were not shared by CSE");
}

void test() {
    const auto output = artifact("firrtl-effects");
    ordered(output);
    sourceLines();
    annotations();
    fullReset(output);
    nodePruning();
    probes(output); layers(output); forwardedProbes();
    hierarchicalModuleName(output);
    terminal(output, "stop", "stop(clk, en, 7) : end", 7, "");
    terminal(output, "stop-negative", "stop(clk, en, -1)", 255, "");
    terminal(output, "assert", "assert(clk, UInt<1>(0), en, \"bad=%d\", data)", 1, "[fatal] bad=9\n");
    terminal(output, "assume", "assume(clk, UInt<1>(0), en, \"assumed=%d\", data)", 1, "[fatal] assumed=9\n");
    terminal(output, "intrinsic", "intrinsic(circt_chisel_ifelsefatal<format=\"intrinsic bad\",label=\"chisel3_builtin\">,clk,UInt<1>(0),en)", 1, "[fatal] intrinsic bad\n");
    terminal(output, "intrinsic-args", "intrinsic(circt_chisel_ifelsefatal<format=\"intrinsic bad %d 0x%x\",label=\"chisel3_builtin\">,clk,UInt<1>(0),en,UInt<8>(42),UInt<8>(42))", 1, "[fatal] intrinsic bad 42 0x2a\n");
    error("effect-width", "    input c : Clock\n    printf(c, UInt<2>(1), \"x\")\n", "UInt<1>");
    error("effect-format", "    input c : Clock\n    printf(c, UInt<1>(1), \"%d\")\n", "argument count");
    error("effect-unknown-intrinsic", "    intrinsic(unknown_effect)\n", "unsupported effect intrinsic");
    error("effect-unknown-format", "    input c : Clock\n    printf(c, UInt<1>(1), \"%q\", UInt<1>(0))\n", "unsupported FIRRTL format");
    error("effect-raw-percent-m", "    input c : Clock\n    printf(c, UInt<1>(1), \"%m\")\n", "unsupported FIRRTL format");
    error("effect-width-percent-c", "    input c : Clock\n    printf(c, UInt<1>(1), \"%0c\", UInt<8>(65))\n", "unsupported FIRRTL format");
    error("effect-special-format", "    input c : Clock\n    printf(c, UInt<1>(1), \"{{SimulationTime}}\")\n", "special format substitution");
    error("effect-unknown-special-format", "    input c : Clock\n    printf(c, UInt<1>(1), \"{{Unknown}}\")\n", "special format substitution");
    error("effect-unclosed-special-format", "    input c : Clock\n    printf(c, UInt<1>(1), \"{{HierarchicalModuleName\")\n", "special format substitution");
    error("effect-force", "    input a : UInt<1>\n    wire p : RWProbe<UInt<1>>\n    define p = rwprobe(a)\n    force_initial(p, UInt<1>(0))\n", "not supported yet");
    error("external-binding", "    inst impl of External\n", "unknown module");
    const auto externalPath = artifact("firrtl-fixtures") / "effect-external.fir";
    std::ofstream(externalPath) << "FIRRTL version 6.0.0\ncircuit top :\n  extmodule External :\n    defname = Impl\n  public module top :\n    inst impl of External\n";
    auto external = read(externalPath, false);
    require(!external.success() && !external.design && diagnostics(external).find("external implementation binding for 'External'") != std::string::npos,
            "missing external implementation did not produce a binding request");
    require(external.modules.size() == 2 && external.modules.front().external && external.modules.front().implementationName == "Impl",
            "external signature was lost with the binding diagnostic");
    std::ofstream(output / "run.mk") << ".PHONY: run ordered full-reset probes layers hier-module-name stop stop-negative assert assume intrinsic intrinsic-args\nrun: ordered full-reset probes layers hier-module-name stop stop-negative assert assume intrinsic intrinsic-args\nordered full-reset probes layers:\n\t$(MAKE) -C $@ -f run.mk run\nhier-module-name stop stop-negative assert assume intrinsic intrinsic-args:\n\t$(MAKE) -C $@ -f run.mk driver\n\t$(MAKE) -C $@ -f check.mk check\n";
}
}
int main() { try { test(); return 0; } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; } }
