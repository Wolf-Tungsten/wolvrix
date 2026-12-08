#include "firrtl_test_fixture.hpp"
#include "dialect/grh/ops.hpp"

#include <tuple>

namespace {
using namespace firrtl_test;

void selection() {
    const auto path=artifact("firrtl-fixtures")/"selection.fir";
    std::ofstream(path)<<R"FIR(FIRRTL version 6.0.0
circuit main :
  module helper :
    output y : UInt<4>
    connect y,UInt<4>(3)
  module state :
    input clk : Clock
    inst r of helper
  public module main :
    output y : UInt<4>
    node n = UInt<4>(7)
    connect y,n
)FIR";
    ingest::IngestRequest request; request.sources.push_back({ingest::SourceLanguage::Firrtl,path,{}});
    auto main=ingest::readSources(request);
    require(main.success() && main.design->findGraph("main") && !main.design->findGraph("helper"),"default top ignored circuit name");
    const auto* selectedTree = main.design->findGraph("main")->semanticTree();
    require(selectedTree && selectedTree->sourceUnit() == "selection.fir",
            "implicit source identity depends on absolute checkout path");
    request.tops={"helper","main"}; auto both=ingest::readSources(request);
    require(both.success() && both.design->graphs().size()==2,"explicit FIRRTL top selection did not lower both modules");
    request.tops={"main","state"}; auto hierarchy=ingest::readSources(request);
    require(hierarchy.success() && hierarchy.design->graphs().size()==3,"multi-top hierarchy did not lower dependencies");
    request.tops={"main","missing"}; auto failed=ingest::readSources(request);
    require(!failed.success() && !failed.design,"failed multi-top read published a partial design");
    request.tops={"missing"}; auto missing=ingest::readSources(request);
    require(!missing.success() && !missing.design && diagnostics(missing).find("missing")!=std::string::npos,"missing top silently succeeded");
    request.tops={"main"}; request.sources.push_back({ingest::SourceLanguage::Firrtl,path,"other"});
    auto ambiguous=ingest::readSources(request);
    require(!ambiguous.success() && !ambiguous.design && diagnostics(ambiguous).find("ambiguous")!=std::string::npos,"ambiguous module identity silently bound");
}
void sourceInfoOwnership() {
    const std::string first = "@[/long/source/path/that/exceeds/small/string/storage/First.scala 152:69]";
    const std::string second = "@[/another/long/source/path/that/exceeds/small/string/storage/Second.scala 153:70]";
    auto result = text("source-info-ownership",
        "    input a : UInt<5>\n"
        "    input b : UInt<5>\n"
        "    output y : UInt<8>\n"
        "    node n = add(and(a, b), or(a, b)) " + first + "\n"
        "    connect y, add(and(n, n), or(n, n)) " + second + "\n");
    require(result.success(), diagnostics(result));
    result.sourceOwners.clear();
    const auto check = [&](const ::wolvrix::lib::core::Graph& graph) {
        unsigned checked = 0;
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if (kind != ::wolvrix::lib::dialect::grh::op::bitAnd && kind != ::wolvrix::lib::dialect::grh::op::bitOr && kind != ::wolvrix::lib::dialect::grh::op::add) continue;
            const auto loc = graph.opSrcLoc(op);
            require(loc && (loc->line == 7 || loc->line == 8),
                    "nested expression source line lost: " + std::string(::wolvrix::lib::core::toString(kind)) +
                    " line=" + (loc ? std::to_string(loc->line) : "<missing>"));
            const auto& expected = loc->line == 7 ? first : second;
            require(loc->note == expected, "nested expression source info borrowed temporary storage");
            for (const auto value : graph.opResults(op)) {
                const auto valueLoc = graph.valueSrcLoc(value);
                require(valueLoc && valueLoc->note == expected, "expression result source info changed");
            }
            ++checked;
        }
        require(checked == 6, "source info fixture did not exercise nested expressions on both lines");
    };
    check(*result.design->findGraph("top"));
    wolvrix::lib::core::StoreOptions options;
    options.emitSourceLocations = true;
    const auto serialized = wolvrix::lib::core::StoreJson().storeToString(*result.design, options);
    require(serialized.has_value(), "source info checkpoint store failed");
    auto stored = ::wolvrix::lib::core::Design::fromJsonString(*serialized);
    check(*stored.findGraph("top"));
}
void interfaceSummaryFixedPoint() {
    const auto path = artifact("firrtl-fixtures") / "interface-summary.fir";
    const std::string source = R"FIR(FIRRTL version 6.0.0
circuit top :
  module leaf :
    input a : UInt
    input rst : Reset
    output y : UInt
    output resetOut : Reset
    wire internal : UInt
    node increment = add(a, UInt<1>(1))
    connect internal, increment
    connect y, internal
    connect resetOut, rst
  module middle :
    input a : UInt
    input rst : Reset
    output y : UInt
    output resetOut : Reset
    inst child of leaf
    connect child.a, a
    connect child.rst, rst
    node shifted = shl(child.y, 2)
    connect y, shifted
    connect resetOut, child.resetOut
  module unreachable :
    node bad = add(UInt<1>(0), SInt<1>(0))
  public module top :
    input a : UInt<7>
    input arst : AsyncReset
    output y : UInt
    output resetOut : AsyncReset
    inst child of middle
    connect child.a, a
    connect child.rst, arst
    connect y, child.y
    connect resetOut, child.resetOut
)FIR";
    std::ofstream(path) << source;
    std::optional<std::string> expected;
    for (const auto threads : {std::size_t{1}, std::size_t{4}, std::size_t{4}}) {
        ingest::IngestRequest request;
        request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "summary"});
        request.firrtl.lowerThreads = threads;
        const auto result = ingest::readSources(request);
        require(result.success(), diagnostics(result));
        require(result.design->graphs().size() == 3 && !result.design->findGraph("unreachable"),
                "summary construction eagerly lowered an unreachable semantic failure");
        const auto check = [&](std::string_view module, int outputWidth) {
            const auto found = std::find_if(result.modules.begin(), result.modules.end(),
                [&](const auto& signature) { return signature.name == module; });
            require(found != result.modules.end(), "resolved summary interface is missing");
            for (const auto& port : found->ports) {
                if (port.name == "a") require(port.elementWidth == 7, "parent width did not propagate through a child input");
                if (port.name == "y") require(port.elementWidth == outputWidth, "derived output width did not propagate through the hierarchy");
                if (port.name == "rst" || port.name == "resetOut")
                    require(port.sourceType == "AsyncReset", "abstract Reset did not propagate through local and child connections");
            }
        };
        check("leaf", 8); check("middle", 10); check("top", 10);
        wolvrix::lib::core::StoreJson store;
        const auto json = store.storeToString(*result.design);
        require(json.has_value(), "summary result could not be stored");
        if (!expected) expected = *json;
        require(*expected == *json, "parse/summary worker completion order changed published GRH");
    }
    const auto invalidPath = artifact("firrtl-fixtures") / "interface-summary-syntax.fir";
    std::ofstream(invalidPath) << source << "  module unreachableSyntax :\n    mystery first\n    mystery second\n";
    std::vector<std::string> expectedDiagnostics;
    for (const auto threads : {std::size_t{1}, std::size_t{4}}) {
        ingest::IngestRequest request;
        request.sources.push_back({ingest::SourceLanguage::Firrtl, invalidPath, "summary"});
        request.firrtl.lowerThreads = threads;
        const auto result = ingest::readSources(request);
        require(!result.success() && !result.design, "unreachable syntax errors were omitted by worker parsing");
        std::vector<std::string> actual;
        for (const auto& diagnostic : result.diagnostics)
            actual.push_back(diagnostic.context + ":" + std::to_string(diagnostic.location ? diagnostic.location->line : 0) + ":" + diagnostic.message);
        require(actual.size() >= 2, "worker parser did not retain independent unreachable syntax errors");
        if (expectedDiagnostics.empty()) expectedDiagnostics = actual;
        require(expectedDiagnostics == actual, "parallel syntax diagnostics lost source/module ordering");
    }
}
void deferredSummaryDiagnostics() {
    for (const auto& [name, body, message] : std::vector<std::tuple<std::string, std::string, std::string>>{
        {"predicate", "    input sel : UInt<2>\n    when sel : skip\n", "when predicate must have at most one bit"},
        {"reset", "    input clk : Clock\n    input rst : AsyncReset\n    input d : UInt<8>\n"
                  "    regreset state : UInt<8>, clk, rst, d\n", "asynchronous reset value"}}) {
        const auto path = artifact("firrtl-fixtures") / ("summary-diagnostic-" + name + ".fir");
        std::ofstream(path) << "FIRRTL version 6.0.0\ncircuit top :\n  module first :\n" << body <<
            "  module second :\n    node bad = add(UInt<1>(0), SInt<1>(0))\n"
            "  module top :\n    inst a of first\n    inst b of second\n";
        for (const auto threads : {std::size_t{1}, std::size_t{4}}) {
            ingest::IngestRequest request;
            request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "summary-diagnostics"});
            request.firrtl.lowerThreads = threads;
            const auto result = ingest::readSources(request);
            require(!result.success() && !result.design && !result.diagnostics.empty(),
                    "deferred summary validation accepted an invalid child");
            require(result.diagnostics.front().context == "first" &&
                    result.diagnostics.front().message.find(message) != std::string::npos,
                    "a later immediate type error overtook an earlier child's deferred diagnostic");
        }
    }
}
void test() {
    sourceInfoOwnership();
    interfaceSummaryFixedPoint();
    deferredSummaryDiagnostics();
    selection();
    const auto fixtures = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "comb";
    design(fixtures / "parallel_symbols.fir");
    const auto path = fixtures / "basic.fir";
    auto source = design(path); auto& graph = *source.findGraph("top");
    require(graph.valueWidth(graph.findValue("selected")) == 6, "inferred wire width lost FIRRTL add carry");
    for (const auto value : graph.values()) require(graph.valueDomain(value) == ::wolvrix::lib::core::LogicDomain::FourState, "FIRRTL silently projected to TwoState");
    auto inspection = node::inspect(graph); require(inspection.errors.empty(), inspection.report(graph));
    require(graph.semanticTree(), "FIRRTL node annotations have no SemanticTree");
    for (const std::string_view name : {"n0", "n1", "repeated", "alias", "constant", "result"}) {
        const auto value = graph.findValue(name);
        const auto ids = graph.valueSemanticIds(value);
        require(ids.size() == 1 && graph.semanticTree()->path(ids.front()) ==
                std::vector<std::string>({"top", std::string(name)}),
                "named computation or alias lost its leaf Node before simplify");
    }
    require(count(graph, ::wolvrix::lib::dialect::grh::op::bitAnd) == 4, "node expressions copied or prematurely shared");
    bool sourceInfo = false;
    for (const auto op : graph.operations()) if (auto loc = graph.opSrcLoc(op); loc && loc->note.find("comb.scala") != std::string::npos) sourceInfo = true;
    require(sourceInfo, "source info did not reach ordinary GRH");
    run(source, std::make_unique<tx::GrhVerifyPass>());
    auto checkpoint = roundTrip(source); valid(checkpoint);
    // Exercise the later optimization pass with the explicit ingest opt-out
    // until it maintains Node evolution.
    auto unannotated = design(path, false);
    require(!unannotated.findGraph("top")->semanticTree(), "disabled node annotations still present");
    run(unannotated, std::make_unique<tx::SimplifyPass>());
    valid(unannotated); require(count(*unannotated.findGraph("top"), ::wolvrix::lib::dialect::grh::op::bitAnd) == 1,
                              "ordinary cross-source CSE changed");
    auto stored = roundTrip(unannotated); valid(stored); run(stored, std::make_unique<tx::GrhVerifyPass>());
    auto aggregate = design(fixtures / "aggregate.fir", false);
    run(aggregate, std::make_unique<tx::GrhVerifyPass>());
    auto aggregateRestored = roundTrip(aggregate);
    valid(aggregateRestored);
    const auto& aggregateGraph = *aggregateRestored.findGraph("top");
    const auto updates = count(aggregateGraph, ::wolvrix::lib::dialect::grh::op::combArrayUpdate);
    require(updates > 0, "aggregate fixture has no combinational array updates");
    design(fixtures / "signed.fir", false);
}
}
int main() {
    try { test(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
