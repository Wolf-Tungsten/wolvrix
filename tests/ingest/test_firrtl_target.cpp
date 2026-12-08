#include "firrtl_test_fixture.hpp"
#include "dialect/grh/ops.hpp"

namespace {
using namespace firrtl_test;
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
    auto jtag = restored.clone();
    jtag.cloneGraph(request.tops[2], "top");
    for (const auto& name : request.tops) jtag.deleteGraph(name);
    jtag.markAsTop("top");
    require(count(*jtag.findGraph("top"), ::wolvrix::lib::dialect::grh::op::systemTask) == 1, "frozen verification layer lost its intrinsic");
    auto clockgate = restored.clone();
    clockgate.cloneGraph("MbistClockGateCell", "top");
    for (const auto& name : request.tops) { clockgate.unmarkAsTop(name); }
    clockgate.markAsTop("top");
    ::wolvrix::lib::core::SessionStore clockgateSession;
    pass(clockgate, clockgateSession, "hier-flatten");
    pass(clockgate, clockgateSession, "latch-transparent-read");
    const auto& clockgraph = *clockgate.findGraph("top");
    require(count(clockgraph, ::wolvrix::lib::dialect::grh::op::instance) == 0 && count(clockgraph, ::wolvrix::lib::dialect::grh::op::blackbox) == 0,
        "frozen ClockGate did not bind a real SV implementation");
    require(!node::inspect(clockgraph).nodes.empty(), "frozen clockgate lost FIRRTL node provenance");
    require(std::count_if(result.dependencies.begin(), result.dependencies.end(), [](const auto& entry) { return entry.starts_with("inline:"); }) == 1,
        "frozen mixed read collected unreachable blackboxes");
    std::cout << "frozen Queue2/SRAM/Jtag/ClockGate ingest and JSON verified\n";
}
}
int main(int argc, char** argv) { try { require(argc == 2, "expected frozen FIRRTL input"); test(argv[1]); return 0; } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; } }
