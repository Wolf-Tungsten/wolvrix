#include "firrtl_grhsim_fixture.hpp"
#include "core/grh_binary.hpp"
#include "dialect/grh/ops.hpp"

#include <tuple>

namespace {
using namespace firrtl_test;

constexpr std::string_view basicDriver = R"CPP(#include <cassert>
int main() {
    GrhSIM_top model;
    for (unsigned epoch=0; epoch<3; ++epoch) {
        model.init();
        for (unsigned a=0; a<32; ++a) for (unsigned b=0; b<8; ++b) for (unsigned s=0; s<2; ++s) {
            model.a=a; model.b=b; model.sel=s; model.eval();
            assert(model.y == (a&b)+(s?3:2));
            assert(model.local == 2*(a&b));
            assert(model.aliasOut == a && model.constantOut == 42);
        }
    }
}
)CPP";
constexpr std::string_view signedDriver = R"CPP(#include <cassert>
#include <cstdint>
int main() {
    GrhSIM_top model; model.init();
    for(int a=-16;a<16;++a) for(int b=-4;b<4;++b) for(unsigned sh=0;sh<4;++sh) {
        model.a = unsigned(a) & 31;
        model.b = unsigned(b) & 7;
        model.sh = sh;
        model.eval();
        assert((unsigned(model.sum)&63)==(unsigned(a+b)&63));
        assert((unsigned(model.product)&255)==(unsigned(a*b)&255));
        assert((unsigned(model.quotient)&63)==(unsigned(b?a/b:0)&63));
        assert((unsigned(model.remainder)&7)==(unsigned(b?a%b:0)&7));
        assert(model.less==(a<b) && model.bitxor==(unsigned(a^b)&31));
        assert((unsigned(model.left)&255)==(unsigned(a*(1<<sh))&255));
        const int scale=1<<sh;
        const int right=a>=0 ? a/scale : -((-a+scale-1)/scale);
        assert((unsigned(model.right)&31)==(unsigned(right)&31));
        assert((unsigned(model.negative)&63)==(unsigned(-a)&63));
    }
}
)CPP";
constexpr std::string_view aggregateDriver = R"CPP(#include <cassert>
#include <cstdint>

int main() {
    GrhSIM_top model;
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        model.init();
        for (unsigned n = 0; n < 64; ++n) for (unsigned i = 0; i < 4; ++i) for (unsigned j = 0; j < 4; ++j) {
            const uint64_t data = (n * 149 + 0x3579) & 65535, small = (n * 17 + 0x53) & 255;
            const unsigned sel = n & 1, sel2 = (n >> 1) & 1;
            model.packet__DOT__valid = n & 3;
            model.packet__DOT__data = data;
            model.packet__DOT__meta__DOT__flag = (n >> 2) & 3;
            model.other__DOT__valid = (n >> 1) & 3;
            model.other__DOT__data = small;
            model.other__DOT__meta__DOT__flag = (n >> 3) & 3;
            model.one = n & 1;
            model.sel = sel;
            model.sel2 = sel2;
            model.i = i;
            model.j = j;
            model.data = n & 15;
            model.eval();

            auto table = data;
            const auto write = [&](unsigned row, unsigned col, uint64_t value) {
                const auto offset = (row * 2 + col) * 4;
                table = (table & ~(UINT64_C(15) << offset)) | (value << offset);
            };
            if (i < 2 && j < 2) {
                if (sel) write(i, j, n & 15);
                if (sel2) write(j, i, 15);
            }
            uint64_t selected = 0;
            for (unsigned cell = 0; cell < 4; ++cell)
                selected |= (sel ? (data >> (cell * 4)) & 15 : (small >> (cell * 2)) & 3) << (cell * 5);
            assert(model.packed == table && model.tableOut == table);
            assert(model.equal == 1 && model.single == (n & 1));
            assert(model.readOut == (i < 2 && j < 2 ? (table >> ((i * 2 + j) * 4)) & 15 : 0));
            assert(model.result__DOT__data == selected);
            assert(model.result__DOT__valid == (sel ? (n & 3) : ((n >> 1) & 3)));
            assert(model.result__DOT__meta__DOT__flag == (sel ? ((n >> 2) & 3) : ((n >> 3) & 3)));
            assert(model.sub == (i < 2 ? (table >> (i * 8)) & 255 : 0));
            assert(model.lastOut == (data & 255));
        }
    }
}
)CPP";

constexpr std::string_view symbolsDriver = R"CPP(#include <cassert>
#include <initializer_list>

int main() {
    GrhSIM_top model;
    model.init();
    for (const unsigned value : {0u, 1u, 17u, 255u, 8191u}) {
        model.a = value & 255;
        model.b = value;
        model.eval();
        assert(model.y == 255 && model.z == value);
    }
}
)CPP";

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
    const auto output = artifact("firrtl-comb-sim");
    simulate(design(fixtures / "parallel_symbols.fir"), output / "symbols", symbolsDriver);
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
    Oracle oracle(graph);
    for (unsigned a = 0; a < 32; ++a) for (unsigned b = 0; b < 8; ++b) for (unsigned sel = 0; sel < 2; ++sel) {
        const std::map<std::string, uint64_t> inputs{{"a", a}, {"b", b}, {"sel", sel}};
        require(oracle.output("y", inputs) == (a & b) + (sel ? 3 : 2), "last connect or node reference changed");
        require(oracle.output("local", inputs) == 2 * (a & b), "node internal expression changed");
    }
    run(source, std::make_unique<tx::GrhVerifyPass>());
    auto checkpoint = roundTrip(source); valid(checkpoint);
    simulate(source, output / "basic-raw", basicDriver);
    // Exercise the later optimization pass with the explicit ingest opt-out
    // until it maintains Node evolution.
    auto unannotated = design(path, false);
    require(!unannotated.findGraph("top")->semanticTree(), "disabled node annotations still present");
    run(unannotated, std::make_unique<tx::SimplifyPass>());
    valid(unannotated); require(count(*unannotated.findGraph("top"), ::wolvrix::lib::dialect::grh::op::bitAnd) == 1,
                              "ordinary cross-source CSE changed");
    auto stored = roundTrip(unannotated); valid(stored); run(stored, std::make_unique<tx::GrhVerifyPass>());
    simulate(stored, output / "basic-optimized-json", basicDriver);
    auto aggregate = design(fixtures / "aggregate.fir");
    run(aggregate, std::make_unique<tx::GrhVerifyPass>());
    auto aggregateRestored = roundTrip(aggregate);
    valid(aggregateRestored);
    const auto& aggregateGraph = *aggregateRestored.findGraph("top");
    const auto updates = count(aggregateGraph, ::wolvrix::lib::dialect::grh::op::combArrayUpdate);
    require(updates > 0, "aggregate fixture has no combinational array updates");
    simulate(aggregate, output / "aggregate-raw", aggregateDriver);
    simulate(aggregateRestored, output / "aggregate-json", aggregateDriver);
    auto aggregateBinary = wolvrix::lib::store::deserializeDesignBinary(
        wolvrix::lib::store::serializeDesignBinary(aggregate));
    simulate(aggregateBinary, output / "aggregate-binary", aggregateDriver);
    simulate(design(fixtures / "signed.fir", false), output / "signed", signedDriver);
}
}
int main() {
    try { test(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
