#include "dialect/grh/ops.hpp"
#include "firrtl_grhsim_fixture.hpp"

#include <sstream>

namespace {
using namespace firrtl_test;

std::string traceDriver(const wolvrix::lib::core::Graph& graph, std::string_view workload,
                        std::string_view fatalProbe = {}) {
    std::ostringstream driver;
    driver << R"CPP(
#include "target_workload.hpp"
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <sys/wait.h>
#include <type_traits>

int main(int argc, char**) {
    const auto fromScalar = [](const auto& field, std::uint64_t value) {
        using Field = std::remove_cvref_t<decltype(field)>;
        if constexpr (std::is_arithmetic_v<Field>) return static_cast<Field>(value);
        else return Field{value};
    };
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        GrhSIM_top model;
        model.init();
        firrtl_memory_test::)CPP" << workload << R"CPP(([&](const auto& inputs, const auto& expected) {
            std::size_t driven = 0;
)CPP";
    for (const auto& port : graph.inputPorts()) {
        driver << "            if (const auto value = inputs.find(\"" << port.name
               << "\"); value != inputs.end()) {\n"
               << "                model." << port.name << " = fromScalar(model." << port.name
               << ", value->second);\n                ++driven;\n            }\n";
    }
    driver << "            assert(driven == inputs.size());\n            model.eval();\n"
           << "            std::size_t checked = 0;\n";
    for (const auto& port : graph.outputPorts()) {
        driver << "            if (const auto value = expected.find(\"" << port.name
               << "\"); value != expected.end()) {\n"
               << "                assert(model." << port.name << " == fromScalar(model." << port.name
               << ", value->second));\n                ++checked;\n            }\n";
    }
    driver << "            assert(checked == expected.size());\n        });\n" << fatalProbe
           << "    }\n";
    if (!fatalProbe.empty()) {
        driver << R"CPP(
    const int status = std::system("./firrtl_check fail > actual.out 2> actual.err");
    assert(status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    std::ifstream stdoutFile("actual.out");
    std::ifstream stderrFile("actual.err");
    assert(stdoutFile && stdoutFile.peek() == std::ifstream::traits_type::eof());
    assert(stderrFile);
    const std::string errors(std::istreambuf_iterator<char>{stderrFile}, {});
    assert(errors == "[fatal] Assertion failed at JtagShifter.scala:72\n\n");
)CPP";
    }
    driver << "}\n";
    return driver.str();
}

void test(const std::filesystem::path& input) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, input, "frozen-xs"});
    request.tops = {"Queue2_TLBundleA", "sram_array_1p128x138m69s1h0l1b_icache_meta", "JtagBypassChain", "MbistClockGateCell"};
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    request.firrtl.enabledLayers = {"Verification.Assert"};
    auto result = ingest::readSources(request); require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    const auto output = artifact("firrtl-target");
    wolvrix::lib::core::StoreJson store;
    std::ofstream(output / "selected.json") << *store.storeToString(restored);
    for (const auto& name : request.tops) {
        const auto& graph = *restored.findGraph(name);
        if (name != "MbistClockGateCell")
            require(count(graph, ::wolvrix::lib::dialect::grh::op::instance) == 0 && count(graph, ::wolvrix::lib::dialect::grh::op::blackbox) == 0, "target accepted a fake external implementation");
        require(graph.metadata("firrtl.pendingExternalAnnotations").has_value(), "external binding payload was not retained");
    }
    const auto workloadDir = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "memory";
    const auto workload = workloadDir / "target_workload.hpp";
    for (const auto* name : {"queue", "queue-capacity1", "sram", "jtag"}) {
        std::filesystem::create_directories(output / name);
        std::filesystem::copy_file(workloadDir / "workload.hpp", output / name / "workload.hpp",
                                   std::filesystem::copy_options::overwrite_existing);
    }
    const auto selectTop = [&](std::string_view name) {
        auto selected = restored.clone();
        selected.cloneGraph(name, "top");
        for (const auto& original : request.tops) {
            selected.deleteGraph(original);
        }
        selected.markAsTop("top");
        return selected;
    };
    auto queue = selectTop(request.tops[0]);
    const auto queueDriver = traceDriver(*queue.findGraph("top"), "queueTrace");
    simulate(queue, output / "queue", queueDriver, "top", workload);
    tx::ActivityScheduleOptions smallGroups;
    smallGroups.maxOpInComputeSupernode = 1;
    simulate(queue, output / "queue-capacity1", queueDriver, "top", workload, smallGroups);

    auto sram = selectTop(request.tops[1]);
    simulate(sram, output / "sram", R"CPP(
#include "target_workload.hpp"
#include <array>
#include <iostream>

int main() {
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        GrhSIM_top model;
        model.init();
        unsigned cycle = 0;
        const auto pack = [](const auto& data) {
            const auto highLane = data.at("lo1");
            return std::array<std::uint64_t, 3>{data.at("lo0"),
                data.at("hi0") | (highLane << 5), (highLane >> 59) | (data.at("hi1") << 5)};
        };
        firrtl_memory_test::sramTrace([&](const auto& inputs, const auto& expected) {
            model.RW0__DOT__clk = inputs.at("RW0__DOT__clk");
            if (inputs.contains("lo0")) {
                model.RW0__DOT__addr = inputs.at("RW0__DOT__addr");
                model.RW0__DOT__en = inputs.at("RW0__DOT__en");
                model.RW0__DOT__wmode = inputs.at("RW0__DOT__wmode");
                model.RW0__DOT__wmask = inputs.at("RW0__DOT__wmask");
                model.RW0__DOT__wdata = pack(inputs);
            }
            model.eval();
            if (!expected.empty()) {
                const auto words = pack(expected);
                if (model.RW0__DOT__rdata != words) {
                    std::cerr << "Frozen SRAM mismatch at cycle " << cycle
                              << ", address " << unsigned(model.RW0__DOT__addr) << ", expected" << std::hex;
                    for (const auto word : words) std::cerr << ' ' << word;
                    std::cerr << ", got";
                    for (const auto word : model.RW0__DOT__rdata) std::cerr << ' ' << word;
                    std::cerr << '\n';
                    std::exit(1);
                }
                ++cycle;
            }
        });
    }
}
)CPP", "top", workload);

    auto jtag = selectTop(request.tops[2]);
    require(count(*jtag.findGraph("top"), ::wolvrix::lib::dialect::grh::op::systemTask) == 1, "frozen verification layer lost its intrinsic");
    const auto jtagDriver = traceDriver(*jtag.findGraph("top"), "jtagTrace", R"CPP(
        if (argc > 1) {
            model.clock = 0;
            model.reset = 0;
            model.io__DOT__chainIn__DOT__capture = 1;
            model.io__DOT__chainIn__DOT__shift = 1;
            model.io__DOT__chainIn__DOT__update = 0;
            model.eval();
            model.clock = 1;
            model.eval();
            return 99;
        }
)CPP");
    simulate(jtag, output / "jtag", jtagDriver, "top", workload);
    auto clockgate = restored.clone();
    clockgate.cloneGraph("MbistClockGateCell", "top");
    for (const auto& name : request.tops) { clockgate.unmarkAsTop(name); }
    clockgate.markAsTop("top");
    ::wolvrix::lib::core::SessionStore clockgateSession;
    pass(clockgate, clockgateSession, "hier-flatten");
    const auto& clockgraph = *clockgate.findGraph("top");
    require(count(clockgraph, ::wolvrix::lib::dialect::grh::op::instance) == 0 && count(clockgraph, ::wolvrix::lib::dialect::grh::op::blackbox) == 0,
        "frozen ClockGate did not bind a real SV implementation");
    const auto* clockTree = clockgraph.semanticTree();
    require(clockTree && !clockgraph.opSemanticIds(clockgraph.valueDef(
                clockgraph.outputPortValue("out_clock"))).empty(),
            "frozen clockgate lost FIRRTL output provenance");
    require(std::count_if(result.dependencies.begin(), result.dependencies.end(), [](const auto& entry) { return entry.starts_with("inline:"); }) == 1,
        "frozen mixed read collected unreachable blackboxes");
    simulate(clockgate, output / "clockgate", R"CPP(
#include <cassert>
int main() {
    GrhSIM_top model;
    model.init();
    for (unsigned bits = 0; bits < 128; ++bits) {
        model.clock = 0;
        model.reset = 0;
        model.E = bits & 1;
        model.dft__DOT__cgen = (bits >> 1) & 1;
        model.mbist__DOT__req = (bits >> 2) & 1;
        model.mbist__DOT__readen = (bits >> 3) & 1;
        model.mbist__DOT__writeen = (bits >> 4) & 1;
        model.dft__DOT__ram_mcp_hold = 0;
        model.dft__DOT__ram_aux_clk = 0;
        model.dft__DOT__ram_aux_ckbp = 0;
        const bool mbistEnable = model.mbist__DOT__readen || model.mbist__DOT__writeen;
        const bool held = model.dft__DOT__cgen || (model.mbist__DOT__req ? mbistEnable : model.E);
        model.eval();
        assert(!model.out_clock);
        model.clock = 1;
        model.eval();
        assert(model.out_clock == held);
        model.E = !model.E;
        model.dft__DOT__cgen = !model.dft__DOT__cgen;
        model.mbist__DOT__req = !model.mbist__DOT__req;
        model.eval();
        assert(model.out_clock == held);
        model.clock = 0;
        model.eval();
        assert(!model.out_clock);
    }
}
)CPP");
    std::cout << "frozen Queue2/SRAM/Jtag/ClockGate ingest, JSON and GrhSIM scoreboards verified\n";
}
}
int main(int argc, char** argv) { try { require(argc == 2, "expected frozen FIRRTL input"); test(argv[1]); return 0; } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; } }
