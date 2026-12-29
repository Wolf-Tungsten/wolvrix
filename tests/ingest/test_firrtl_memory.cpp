#include "firrtl_emit_fixture.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "../transform/grhsim_oracle.hpp"
#include "data/firrtl/memory/workload.hpp"

#include <array>

namespace {
using namespace firrtl_test;
std::vector<std::string> models;
void requireNoAddressCompare(const ::wolvrix::lib::core::Design& design, const std::string& name) {
    const auto graph = design.findGraph("top");
    for (const auto op : graph->operations()) {
        require(graph->opKind(op) != ::wolvrix::lib::dialect::grh::op::lt,
                name + " emitted a redundant memory address comparison");
    }
}
void aggregateAndClocks(const std::string& name) {
    auto result = read(std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "memory" / (name + ".fir"), false);
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    grhsim_test::Oracle oracle(*restored.findGraph("top"));
    const auto check = [&](const firrtl_memory_test::Values& inputs, const firrtl_memory_test::Values& expected) {
        const auto observation = oracle.eval(inputs);
        for (const auto& [port, value] : expected) {
            const auto bits = slang::SVInt::fromString(observation.outputs.at(port));
            require((bits.getRawPtr()[0] & ((uint64_t{1} << bits.getBitWidth()) - 1)) == value, name + " scoreboard mismatch " + port);
        }
    };
    if (name == "masked") firrtl_memory_test::maskTrace(check);
    else if (name == "chirrtl") firrtl_memory_test::chirrtlTrace(check);
    else firrtl_memory_test::multiClockTrace(check);
    const auto workload = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "memory/workload.hpp";
    const std::string trace = name == "masked" ? "maskTrace" : name == "chirrtl" ? "chirrtlTrace" : "multiClockTrace";
    std::string driver = "#include \"model/grhsim_top.hpp\"\n#include \"" + workload.string() + "\"\nint main(){for(int epoch=0;epoch<3;++epoch){GrhSIM_top m;m.init();firrtl_memory_test::" + trace + "([&](const auto& inputs,const auto& expected){\n";
    for (const auto& port : restored.findGraph("top")->inputPorts()) {
        driver += "if(const auto v=inputs.find(\"" + port.name + "\");v!=inputs.end()) {";
        if (port.name == "data__DOT__a" || port.name == "mask__DOT__a") {
            const auto width = port.name == "data__DOT__a" ? 4 : 1;
            driver += "m." + port.name + "[0]=v->second&" + std::to_string((1 << width) - 1) + ";m." + port.name + "[1]=v->second>>" + std::to_string(width) + ";";
        } else driver += "m." + port.name + "=v->second;";
        driver += "}\n";
    }
    driver += "m.eval();\n";
    if (name == "masked") driver += "if(!expected.empty()&&(uint64_t(m.y__DOT__a[0])|(uint64_t(m.y__DOT__a[1])<<4))!=expected.at(\"y__DOT__a\"))throw std::runtime_error(\"compiled aggregate mask\");if(!expected.empty()&&(uint64_t(m.y__DOT__b)&31)!=expected.at(\"y__DOT__b\"))throw std::runtime_error(\"compiled signed mask\");";
    else driver += "if(!expected.empty()&&m.y!=expected.at(\"y\"))throw std::runtime_error(\"compiled memory " + name + "\");";
    driver += "});}}\n";
    generate(restored, artifact("firrtl-memory") / name, driver); models.push_back(name);
}
void matrix(int readLatency, int writeLatency, const std::string& policy, bool independent = false, bool aliases = false) {
    const auto name = std::string(aliases ? "alias-" : independent ? "independent-" : "matrix-") + policy + "-r" + std::to_string(readLatency) + "-w" + std::to_string(writeLatency);
    std::string source = "    input clk : Clock\n    input ren : UInt<1>\n    input wen : UInt<1>\n    input mask : UInt<1>\n    input raddr : UInt<2>\n    input waddr : UInt<2>\n    input data : UInt<8>\n    output y : UInt<8>\n    mem m :\n      data-type => UInt<8>\n      depth => 3\n      reader => r\n      writer => w\n      read-latency => " + std::to_string(readLatency) + "\n      write-latency => " + std::to_string(writeLatency) + "\n      read-under-write => " + policy + R"FIR(
    connect m.r.addr, raddr
    connect m.r.en, ren
    connect m.r.clk, clk
    connect m.w.addr, waddr
    connect m.w.en, wen
    connect m.w.clk, clk
    connect m.w.data, data
    connect m.w.mask, mask
    connect y, m.r.data
)FIR";
    if (independent) {
        source.replace(source.find("input clk : Clock"), std::string_view("input clk : Clock").size(), "input rclk : Clock\n    input wclk : Clock");
        source.replace(source.find("m.r.clk, clk"), std::string_view("m.r.clk, clk").size(), "m.r.clk, rclk");
        source.replace(source.find("m.w.clk, clk"), std::string_view("m.w.clk, clk").size(), "m.w.clk, wclk");
    } else if (aliases) {
        source.insert(source.find("    mem m :"), "    node readClock = clk\n    wire writeClock : Clock\n    connect writeClock, clk\n");
        source.replace(source.find("m.r.clk, clk"), std::string_view("m.r.clk, clk").size(), "m.r.clk, readClock");
        source.replace(source.find("m.w.clk, clk"), std::string_view("m.w.clk, clk").size(), "m.w.clk, writeClock");
    }
    auto result = unannotatedText(name, source);
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    requireNoAddressCompare(restored, name);
    grhsim_test::Oracle oracle(*restored.findGraph("top"));
    const auto check = [&](const firrtl_memory_test::Values& inputs, const firrtl_memory_test::Values& expected) {
        const auto observation = oracle.eval(inputs);
        for (const auto& [port, value] : expected) {
            const auto actual = slang::SVInt::fromString(observation.outputs.at(port)).as<uint64_t>();
            require(actual && *actual == value, name + ": " + port + " got " + observation.outputs.at(port) + " expected " + std::to_string(value));
        }
    };
    if (independent) firrtl_memory_test::independentTrace(readLatency, writeLatency, policy, check);
    else firrtl_memory_test::standardTrace(readLatency, writeLatency, policy, check);
    const auto workload = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "memory/workload.hpp";
    std::string driver = "#include \"model/grhsim_top.hpp\"\n#include \"" + workload.string() + "\"\nint main(){for(int epoch=0;epoch<3;++epoch){GrhSIM_top m;m.init();firrtl_memory_test::" + std::string(independent ? "independentTrace" : "standardTrace") + "(" + std::to_string(readLatency) + "," + std::to_string(writeLatency) + ",\"" + policy + "\",[&](const auto& inputs,const auto& expected){\n";
    for (const auto& port : restored.findGraph("top")->inputPorts())
        driver += "if(const auto v=inputs.find(\"" + port.name + "\");v!=inputs.end()) m." + port.name + "=v->second;\n";
    driver += "m.eval();for(const auto& [port,value]:expected)if(m.y!=value)throw std::runtime_error(\"" + name + " compiled mismatch got \"+std::to_string(m.y)+\" expected \"+std::to_string(value));});}}\n";
    generate(restored, artifact("firrtl-memory") / name, driver); models.push_back(name);
}
void standard() {
    auto result = unannotatedText("memory-standard", R"FIR(    input clk : Clock
    input wen : UInt<1>
    input ren : UInt<1>
    input addr : UInt<2>
    input data : UInt<8>
    input mask : UInt<1>
    output y : UInt<8>
    mem m :
      data-type => UInt<8>
      depth => 4
      read-latency => 1
      write-latency => 2
      read-under-write => old
      reader => r
      writer => w
    connect m.r.addr, addr
    connect m.r.en, ren
    connect m.r.clk, clk
    connect m.w.addr, addr
    connect m.w.en, wen
    connect m.w.clk, clk
    connect m.w.data, data
    connect m.w.mask, mask
    connect y, m.r.data
)FIR");
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    grhsim_test::Oracle oracle(*restored.findGraph("top"));
    oracle.eval({{"clk", 0}, {"wen", 1}, {"ren", 1}, {"addr", 2}, {"data", 53}, {"mask", 1}});
    oracle.eval({{"clk", 1}}); oracle.eval({{"clk", 0}, {"wen", 0}}); oracle.eval({{"clk", 1}});
    oracle.eval({{"clk", 0}});
    require(slang::SVInt::fromString(oracle.eval({{"clk", 1}}).outputs.at("y")).as<uint64_t>() == 53, "standard memory delayed write/read mismatch");
    generate(restored, artifact("firrtl-memory") / "standard", R"CPP(#include "model/grhsim_top.hpp"
#include <stdexcept>
int main(){for(int epoch=0;epoch<3;++epoch){GrhSIM_top m;m.init();m.clk=0;m.wen=1;m.ren=1;m.addr=2;m.data=53;m.mask=1;m.eval();m.clk=1;m.eval();m.clk=0;m.wen=0;m.eval();m.clk=1;m.eval();m.clk=0;m.eval();m.clk=1;m.eval();if(m.y!=53)throw std::runtime_error("standard compiled mismatch");}}
)CPP");
}
void fourState() {
    const auto path = artifact("firrtl-fixtures") / "memory-four-state.fir";
    std::ofstream(path) << R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input clk : Clock
    input ren : UInt<1>
    input wen : UInt<1>
    input addr : UInt<1>
    input data : UInt<8>
    output y : UInt<8>
    mem m :
      data-type => UInt<8>
      depth => 2
      reader => r
      writer => w
      read-latency => 2
      write-latency => 1
      read-under-write => undefined
    connect m.r.addr, addr
    connect m.r.en, ren
    connect m.r.clk, clk
    connect m.w.addr, addr
    connect m.w.en, wen
    connect m.w.clk, clk
    connect m.w.data, data
    connect m.w.mask, UInt<1>(1)
    connect y, m.r.data
)FIR";
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "fixture"});
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    request.firrtl.nodeAnnotations = false;
    auto result = ingest::readSources(request); require(result.success(), diagnostics(result));
    require(diagnostics(result).find("read-under-write=undefined") != std::string::npos,
            "undefined read-under-write did not emit a warning");
    auto restored = roundTrip(*result.design); valid(restored);
    const auto& graph = *restored.findGraph("top");
    std::size_t addressPipelines = 0;
    for (const auto op : graph.operations()) {
        for (const auto attr : graph.opAttrRange(op)) {
            if (attr.key() != "firrtl.memoryPipeline") continue;
            ++addressPipelines;
            require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, op).width == 1,
                    "undefined read created non-address pipeline state");
        }
    }
    require(addressPipelines == 2, "undefined two-stage read must only delay the address");
    grhsim_test::Oracle oracle(graph, {}, nullptr, true);
    const auto cycle = [&](uint64_t ren, uint64_t wen, uint64_t data) {
        oracle.eval({{"clk", 0}, {"ren", ren}, {"wen", wen}, {"addr", 1}, {"data", data}});
        return slang::SVInt::fromString(oracle.eval({{"clk", 1}}).outputs.at("y"));
    };
    cycle(0, 1, 91);
    cycle(1, 0, 0);
    require(cycle(1, 0, 0).as<uint64_t>() == 91, "defined read did not survive FourState GRH");
    cycle(1, 0, 0);
    require(cycle(1, 1, 37).as<uint64_t>() == 37, "undefined read-under-write must use new-value collision behavior");
    require(cycle(1, 0, 0).as<uint64_t>() == 37, "address-delayed read did not observe the committed write");
    require(cycle(1, 0, 0).as<uint64_t>() == 37, "later read changed the committed value");
    cycle(0, 0, 0);
    require(cycle(0, 0, 0).as<uint64_t>() == 37, "undefined disabled read must remain ungated");
}
void heldReadAddress() {
    auto held = unannotatedText("memory-held-read", R"FIR(    input clk : Clock
    input en : UInt<1>
    input wr : UInt<1>
    input addr : UInt<2>
    input data : UInt<8>
    output y : UInt<8>
    smem m : UInt<8>[4]
    when en :
      rdwr mport p = m[addr], clk
      when wr : connect p, data
    connect y, p
)FIR", ingest::FirrtlInvalidPolicy::Firtool);
    require(held.success(), diagnostics(held));
    grhsim_test::Oracle memory(*held.design->findGraph("top"));
    const auto read = [&](uint64_t en, uint64_t wr, uint64_t addr, uint64_t data) {
        memory.eval({{"clk", 0}, {"en", en}, {"wr", wr}, {"addr", addr}, {"data", data}});
        return slang::SVInt::fromString(memory.eval({{"clk", 1}}).outputs.at("y")).as<uint64_t>();
    };
    read(1, 1, 2, 42);
    require(read(1, 0, 2, 0) == 42 && read(1, 1, 1, 73) == 42 &&
            read(0, 0, 3, 0) == 42 && read(1, 0, 1, 0) == 73, "disabled read changed the address");
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl,
        artifact("firrtl-fixtures") / "memory-held-read.fir", "random-read"});
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Firtool;
    request.firrtl.randomizeDisabledReads = true;
    auto randomized = ingest::readSources(request);
    require(randomized.success(), diagnostics(randomized));
    valid(*randomized.design);
    require(count(*randomized.design->findGraph("top"), ::wolvrix::lib::dialect::grh::op::systemFunction) == 1,
            "disabled read must sample one random word per port clock");

    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::FirtoolSv;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    auto sv = ingest::readSources(request);
    require(sv.success(), diagnostics(sv));
    const auto& graph = *sv.design->findGraph("top");
    require(std::get<std::string>(*graph.metadata("firrtl.invalidPolicy")) == "firtool-sv" &&
            count(graph, ::wolvrix::lib::dialect::grh::op::systemFunction) == 0,
            "disabled SV read should return X without a random draw");
    grhsim_test::Oracle model(graph, {}, nullptr, true);
    const auto sample = [&](uint64_t en, uint64_t wr, uint64_t addr, uint64_t data) {
        model.eval({{"clk", 0}, {"en", en}, {"wr", wr}, {"addr", addr}, {"data", data}});
        return slang::SVInt::fromString(model.eval({{"clk", 1}}).outputs.at("y"));
    };
    const auto x = slang::SVInt::createFillX(8, false);
    require(exactlyEqual(sample(1, 1, 2, 42), x), "shared port did not return X during write");
    require(sample(1, 0, 2, 0).as<uint64_t>() == 42, "shared port lost its enabled read");
    require(exactlyEqual(sample(0, 0, 2, 0), x), "disabled read incorrectly held known data");
    require(sample(1, 0, 2, 0).as<uint64_t>() == 42, "disabled read changed memory contents");

    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Random;
    auto powerUp = ingest::readSources(request);
    require(powerUp.success(), diagnostics(powerUp));
    auto restored = roundTrip(*powerUp.design);
    valid(restored);
    const auto& ram = *restored.findGraph("top");
    std::size_t states = 0;
    for (const auto op : ram.operations()) {
        if (ram.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerDecl) continue;
        ++states;
        const auto init = ::wolvrix::lib::dialect::grh::stateInitSpec(ram, op);
        require(::wolvrix::lib::core::readAttribute<bool>(ram, op, "grhsim.randomInit").value_or(false) &&
                init.size() == 1 && init.front().kind == ::wolvrix::lib::dialect::grh::InitKind::Random,
                "memory or pipeline lost random power-up");
    }
    require(states == 4, "expected memory, delayed address, read enable and write mode");
}
void svCombinationalRead() {
    auto result = unannotatedText("memory-sv-comb", R"FIR(    input clk : Clock
    input en : UInt<1>
    input data : UInt<8>
    output y : UInt<8>
    output tied : UInt<1>
    output quotient : UInt<8>
    cmem m : UInt<8>[1]
    write mport w = m[UInt<1>(0)], clk
    connect w, data
    when en :
      read mport r = m[UInt<1>(0)], clk
    connect y, r
    invalidate tied
    connect quotient, div(data, en)
)FIR", ingest::FirrtlInvalidPolicy::FirtoolSv);
    require(result.success(), diagnostics(result));
    grhsim_test::Oracle model(*result.design->findGraph("top"), {}, nullptr, true);
    model.eval({{"clk", 0}, {"en", 1}, {"data", 53}});
    const auto enabled = model.eval({{"clk", 1}}).outputs;
    require(slang::SVInt::fromString(enabled.at("y")).as<uint64_t>() == 53, "enabled cmem lost its data");
    const auto disabled = model.eval({{"en", 0}}).outputs;
    require(slang::SVInt::fromString(disabled.at("tied")).as<uint64_t>() == 0, "unresolved invalidate not tied to zero");
    for (const auto* port : {"y", "quotient"})
        require(exactlyEqual(slang::SVInt::fromString(disabled.at(port)), slang::SVInt::createFillX(8, false)),
                std::string("runtime X lost on ") + port);
}
void depthOne() {
    auto result = unannotatedText("memory-depth-one", R"FIR(    input clk : Clock
    input mode : UInt<1>
    input en : UInt<1>
    input mask : UInt<1>
    input data : UInt<8>
    output y : UInt<8>
    mem m :
      data-type => UInt<8>
      depth => 1
      readwriter => p
      read-latency => 0
      write-latency => 1
      read-under-write => new
    connect m.p.addr, UInt<0>(0)
    connect m.p.clk, clk
    connect m.p.en, en
    connect m.p.wmode, mode
    connect m.p.wdata, data
    connect m.p.wmask, mask
    connect y, m.p.rdata
)FIR");
    require(result.success(), diagnostics(result)); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    grhsim_test::Oracle oracle(*restored.findGraph("top"));
    oracle.eval({{"clk", 0}, {"mode", 1}, {"en", 1}, {"mask", 1}, {"data", 93}});
    oracle.eval({{"clk", 1}});
    require(slang::SVInt::fromString(oracle.eval({{"mode", 0}}).outputs.at("y")).as<uint64_t>() == 93, "depth-one zero-address readwriter failed");
    oracle.eval({{"clk", 0}, {"mode", 1}, {"mask", 0}, {"data", 17}}); oracle.eval({{"clk", 1}});
    require(slang::SVInt::fromString(oracle.eval({{"mode", 0}}).outputs.at("y")).as<uint64_t>() == 93, "readwriter mask-zero wrote memory");
    generate(restored, artifact("firrtl-memory") / "depth-one", R"CPP(#include "model/grhsim_top.hpp"
#include <stdexcept>
int main(){GrhSIM_top m;m.init();m.clk=0;m.mode=1;m.en=1;m.mask=1;m.data=93;m.eval();m.clk=1;m.eval();m.mode=0;m.eval();if(m.y!=93)throw std::runtime_error("depth-one readwriter");m.clk=0;m.mode=1;m.mask=0;m.data=17;m.eval();m.clk=1;m.eval();m.mode=0;m.eval();if(m.y!=93)throw std::runtime_error("mask-zero readwriter");}
)CPP");
    models.push_back("depth-one");
}
void chirrtlDepthOne() {
    for (const bool indexed : {false, true}) {
        std::string source = R"FIR(    input clk : Clock
    input wen : UInt<1>
    input addr : UInt<1>
    input data : UInt<8>
    output y : UInt<8>
    cmem m : {data : UInt<8>}[1]
    when wen :
      wire writeAddr : UInt<1>
      connect writeAddr, ADDRESS
      write mport w = m[writeAddr], clk
      connect w.data, data
    node readAddr = ADDRESS
    read mport r = m[readAddr], clk
    connect y, r.data
)FIR";
        const std::string_view address = indexed ? "addr" : "UInt<1>(0)";
        for (auto at = source.find("ADDRESS"); at != std::string::npos; at = source.find("ADDRESS", at + address.size()))
            source.replace(at, 7, address);
        auto result = text(indexed ? "memory-chirrtl-one-dynamic" : "memory-chirrtl-one-fixed", source);
        require(result.success(), diagnostics(result));
        run(*result.design, std::make_unique<tx::GrhVerifyPass>());
        auto restored = roundTrip(*result.design);
        const auto& graph = *restored.findGraph("top");
        const auto reader = indexed ? ::wolvrix::lib::dialect::grh::op::registerReadArrayPort : ::wolvrix::lib::dialect::grh::op::registerReadPort;
        const auto writer = indexed ? ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort : ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort;
        require(count(graph, reader) == 1 && count(graph, writer) == 1, "depth-one CHIRRTL memory port geometry changed");
        grhsim_test::Oracle oracle(graph);
        const auto cycle = [&](uint64_t en, uint64_t data) {
            oracle.eval({{"clk", 0}, {"wen", en}, {"addr", 0}, {"data", data}});
            return slang::SVInt::fromString(oracle.eval({{"clk", 1}}).outputs.at("y")).as<uint64_t>();
        };
        require(cycle(1, 93) == 93 && cycle(0, 17) == 93 && cycle(1, 17) == 17,
                "depth-one CHIRRTL memory failed to read or hold the written data");
    }
}
void bundleRdwr() {
    auto result = unannotatedText("memory-bundle-rdwr", R"FIR(    input clk : Clock
    input addr : UInt<2>
    input wa : UInt<1>
    input wb : UInt<1>
    input a : UInt<8>
    input b : UInt<8>
    output pa : UInt<8>
    output pb : UInt<8>
    output qa : UInt<8>
    output qb : UInt<8>
    cmem m : {a : UInt<8>, b : UInt<8>}[3]
    rdwr mport p = m[addr], clk
    read mport q = m[addr], clk
    when wa :
      connect p.a, a
    when wb :
      connect p.b, b
    connect pa, p.a
    connect pb, p.b
    connect qa, q.a
    connect qb, q.b
)FIR");
    require(result.success(), diagnostics(result)); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    grhsim_test::Oracle oracle(*restored.findGraph("top"));
    firrtl_memory_test::bundleRdwrTrace([&](const firrtl_memory_test::Values& inputs, const firrtl_memory_test::Values& expected) {
        const auto observation = oracle.eval(inputs);
        for (const auto& [port, value] : expected)
            require(slang::SVInt::fromString(observation.outputs.at(port)).as<uint64_t>() == value, "bundle rdwr mode mismatch: " + port);
    });
    const auto workload = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "memory/workload.hpp";
    generate(restored, artifact("firrtl-memory") / "bundle-rdwr",
        "#include \"model/grhsim_top.hpp\"\n#include \"" + workload.string() + "\"\n"
        "int main(){for(int epoch=0;epoch<3;++epoch){GrhSIM_top m;m.init();firrtl_memory_test::bundleRdwrTrace([&](const auto& inputs,const auto& expected){"
        "for(const auto& [port,value]:inputs){if(port==\"clk\")m.clk=value;else if(port==\"addr\")m.addr=value;else if(port==\"wa\")m.wa=value;else if(port==\"wb\")m.wb=value;else if(port==\"a\")m.a=value;else if(port==\"b\")m.b=value;}m.eval();"
        "if(m.pa!=expected.at(\"pa\")||m.pb!=expected.at(\"pb\")||m.qa!=expected.at(\"qa\")||m.qb!=expected.at(\"qb\"))throw std::runtime_error(\"compiled bundle rdwr mode\");});}}\n");
    models.push_back("bundle-rdwr");
}
void partialArrayPort() {
    auto result = unannotatedText("memory-partial-array-port", R"FIR(    input clk : Clock
    input wen : UInt<1>
    input second : UInt<1>
    input a : UInt<4>
    input b : UInt<4>
    output y : UInt<4>[2]
    cmem m : UInt<4>[2][3]
    write mport w = m[UInt<2>(1)], clk
    read mport r = m[UInt<2>(1)], clk
    when wen :
      connect w[0], a
      when second : connect w[1], b
    connect y, r
)FIR");
    require(result.success(), diagnostics(result)); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    const auto& graph = *restored.findGraph("top");
    std::array<bool, 2> writtenLanes{};
    for (const auto writer : graph.operations()) {
        const auto kind = graph.opKind(writer);
        if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind)) continue;
        require(::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph, writer) == 2,
                "partial mport writer must address both the row and the lane");
        const auto operands = graph.opOperands(writer);
        require(graph.valueWidth(operands[3]) == 4 && graph.valueShape(operands[3]).empty(),
                "partial mport writer must carry one leaf of data");
        if (kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort)
            require(graph.valueWidth(operands[4]) == 4 && graph.valueShape(operands[4]).empty(),
                    "partial mport mask must describe one leaf");
        const auto constantIndex = [&](::wolvrix::lib::core::ValueId value) {
            const auto op = graph.getOperation(graph.valueDef(value));
            require(op.kind() == ::wolvrix::lib::dialect::grh::op::constant, "static mport index must be a constant");
            return slang::SVInt::fromString(std::get<std::string>(*op.attr("constValue"))).as<unsigned>().value();
        };
        require(constantIndex(operands[1]) == 1, "partial mport writer targets the wrong row");
        const auto lane = constantIndex(operands[2]);
        require(lane < writtenLanes.size() && !writtenLanes[lane], "duplicate or invalid static mport lane");
        writtenLanes[lane] = true;
    }
    require(writtenLanes[0] && writtenLanes[1], "partial mport lost one of its static lanes");
    grhsim_test::Oracle oracle(graph);
    const auto cycle = [&](unsigned wen, unsigned second, unsigned a, unsigned b) {
        oracle.eval({{"clk", 0}, {"wen", wen}, {"second", second}, {"a", a}, {"b", b}});
        return slang::SVInt::fromString(oracle.eval({{"clk", 1}}).outputs.at("y")).as<uint64_t>();
    };
    require(cycle(1, 1, 3, 12) == 0xc3 && cycle(1, 0, 5, 9) == 0xc5 && cycle(0, 1, 15, 15) == 0xc5,
        "partial array mport lost its shape, mask or untouched element");
    generate(restored, artifact("firrtl-memory") / "partial-array-port", R"CPP(#include "model/grhsim_top.hpp"
#include <stdexcept>
int main(){GrhSIM_top m;m.init();
    const auto cycle=[&](unsigned wen,unsigned second,unsigned a,unsigned b,unsigned expected){
        m.clk=0;m.wen=wen;m.second=second;m.a=a;m.b=b;m.eval();m.clk=1;m.eval();
        if((unsigned(m.y[0])|(unsigned(m.y[1])<<4))!=expected)throw std::runtime_error("partial array mport");
    };
    cycle(1,1,3,12,0xc3);cycle(1,0,5,9,0xc5);cycle(0,1,15,15,0xc5);
}
)CPP");
    models.push_back("partial-array-port");
}
void synchronousLaneRdwr() {
    auto result = unannotatedText("memory-synchronous-lane-rdwr", R"FIR(    input clk : Clock
    input addr : UInt<2>
    input we : UInt<1>
    input lane : UInt<2>
    input data : UInt<4>
    output shared : UInt<4>[2]
    output observed : UInt<4>[2]
    smem m : UInt<4>[2][3] new
    rdwr mport p = m[addr], clk
    read mport q = m[addr], clk
    when we : connect p[lane], data
    connect shared, p
    connect observed, q
)FIR");
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>());
    auto restored = roundTrip(*result.design);
    grhsim_test::Oracle oracle(*restored.findGraph("top"));
    const auto cycle = [&](unsigned addr, unsigned we, unsigned lane, unsigned data,
                           unsigned shared, unsigned observed) {
        oracle.eval({{"clk", 0}, {"addr", addr}, {"we", we}, {"lane", lane}, {"data", data}});
        const auto outputs = oracle.eval({{"clk", 1}}).outputs;
        require(slang::SVInt::fromString(outputs.at("shared")).as<unsigned>() == shared &&
                slang::SVInt::fromString(outputs.at("observed")).as<unsigned>() == observed,
                "synchronous mport read/write mode or lane contents differ");
    };
    cycle(1, 1, 0, 3, 0x00, 0x03);
    cycle(1, 0, 0, 0, 0x03, 0x03);
    cycle(1, 1, 1, 12, 0x00, 0xc3);
    cycle(1, 1, 2, 15, 0xc3, 0xc3);
    cycle(2, 0, 0, 0, 0x00, 0x00);
    cycle(1, 0, 1, 0, 0xc3, 0xc3);
}
void largeMemory() {
    namespace grh = ::wolvrix::lib::dialect::grh;
    auto result = unannotatedText("memory-large", R"FIR(    input clk : Clock
    input addr : UInt<28>
    input data : UInt<64>
    output y : UInt<64>
    cmem m : UInt<64>[268435456]
    read mport r = m[addr], clk
    write mport w = m[addr], clk
    connect w, data
    connect y, r
)FIR");
    require(result.success(), diagnostics(result));
    auto restored = roundTrip(*result.design);
    valid(restored);
    const auto& graph = *restored.findGraph("top");
    bool found = false;
    for (const auto op : graph.operations()) {
        if (graph.opKind(op) != grh::op::registerDecl) continue;
        const auto type = grh::stateLogicalType(graph, op);
        if (type.shape.empty()) continue;
        require(type.width == (int64_t{1} << 34) && type.leafWidth() == 64 &&
                type.shape == std::vector<int64_t>{268435456}, "large memory lost its geometry");
        const auto init = grh::stateInitSpec(graph, op);
        require(init.size() == 1 && init.front().kind == grh::InitKind::Fill,
                "large memory must not materialize a packed initializer");
        found = true;
    }
    require(found, "missing large memory");
    generate(restored, artifact("firrtl-memory") / "large", R"CPP(#include "model/grhsim_top.hpp"
int main() {
    GrhSIM_top ram;
    ram.init();
    ram.addr = 268435455;
    ram.data = 123;
    ram.clk = 0;
    ram.eval();
    ram.clk = 1;
    ram.eval();
    return ram.y != 123;
}
)CPP");
    error("memory-overflow", "    cmem m : UInt<64>[144115188075855872]\n",
          "memory total width exceeds int64 range");
    error("packed-overflow", "    input data : UInt<64>[33554432]\n", "Vector total width exceeds GRH range");
}

void test() {
    largeMemory();
    partialArrayPort();
    synchronousLaneRdwr();
    bundleRdwr();
    fourState(); heldReadAddress(); svCombinationalRead(); depthOne(); chirrtlDepthOne();
    aggregateAndClocks("masked"); aggregateAndClocks("multi-clock"); aggregateAndClocks("chirrtl");
    error("memory-zero-depth", "    cmem m : UInt<8>[0]\n", "depth and write latency");
    error("memory-const-write", "    input clk : Clock\n    cmem m : const UInt<8>[2]\n    write mport w = m[UInt<1>(0)], clk\n    connect w, UInt<8>(1)\n", "constant memory");
    error("memory-inferred-const-write", "    input clk : Clock\n    cmem m : const UInt<8>[2]\n    infer mport w = m[UInt<1>(0)], clk\n    connect w, UInt<8>(1)\n", "constant memory");
    error("memory-non-clock", "    input clk : UInt<1>\n    cmem m : UInt<8>[2]\n    read mport r = m[UInt<1>(0)], clk\n", "Clock type");
    for (const std::string policy : {"old", "new", "undefined"})
        for (const auto [r, w] : {std::pair{0, 1}, {1, 1}, {2, 1}, {1, 2}, {3, 3}}) matrix(r, w, policy);
    for (const std::string policy : {"old", "new", "undefined"})
        for (const auto [r, w] : {std::pair{1, 1}, {2, 1}, {3, 2}, {2, 3}}) matrix(r, w, policy, true);
    for (const std::string policy : {"old", "new", "undefined"}) matrix(2, 1, policy, false, true);
    standard();
    auto result = unannotatedText("memory-cmem", R"FIR(    input clk : Clock
    input wen : UInt<1>
    input addr : UInt<3>
    input data : UInt<8>
    output y : UInt<8>
    cmem m : UInt<8>[4]
    read mport r = m[addr], clk
    when wen :
      write mport w = m[addr], clk
      connect w, data
    connect y, r
)FIR");
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    grhsim_test::Oracle oracle(*result.design->findGraph("top"));
    oracle.eval({{"clk", 0}, {"wen", 1}, {"addr", 2}, {"data", 53}});
    require(slang::SVInt::fromString(oracle.eval({{"clk", 1}}).outputs.at("y")).as<uint64_t>() == 53, "cmem indexed write/read mismatch");
    auto restored = roundTrip(*result.design); valid(restored);
    const auto output = artifact("firrtl-memory");
    generate(restored, output / "cmem", R"CPP(#include "model/grhsim_top.hpp"
#include <stdexcept>
int main(){for(int epoch=0;epoch<3;++epoch){GrhSIM_top m;m.init();m.clk=0;m.wen=1;m.addr=2;m.data=53;m.eval();m.clk=1;m.eval();if(m.y!=53)throw std::runtime_error("cmem compiled mismatch");}}
)CPP");
    std::ofstream make(output / "run.mk");
    make << ".PHONY: run cmem standard";
    for (const auto& name : models) make << ' ' << name;
    make << "\nrun: cmem standard";
    for (const auto& name : models) make << ' ' << name;
    make << "\ncmem standard";
    for (const auto& name : models) make << ' ' << name;
    make << ":\n\t$(MAKE) -C $@ -f run.mk run\n";
}
}
int main() { try { test(); return 0; } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; } }
