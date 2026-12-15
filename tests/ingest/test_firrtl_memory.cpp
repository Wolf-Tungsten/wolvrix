#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "firrtl_four_state_fixture.hpp"
#include "firrtl_grhsim_fixture.hpp"
#include "slang/numeric/SVInt.h"

#include <array>
#include <sstream>

namespace {
using namespace firrtl_test;

void simulateMemoryTrace(const wolvrix::lib::core::Design& design, const std::string& name,
                         std::string_view workload)
{
    const auto& graph = *design.findGraph("top");
    std::ostringstream driver;
    driver << R"CPP(
#include "workload.hpp"
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

int main()
{
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        GrhSIM_top model;
        model.init();
        const auto check = [&](const auto& inputs, const auto& expected) {
            std::size_t driven = 0;
)CPP";
    for (const auto& port : graph.inputPorts()) {
        driver << "            if (const auto input = inputs.find(\"" << port.name
               << "\"); input != inputs.end()) {\n"
               << "                model." << port.name << " = input->second;\n"
               << "                ++driven;\n"
               << "            }\n";
    }
    driver << "            if (driven != inputs.size()) throw std::runtime_error(\"unknown workload input\");\n"
           << "            model.eval();\n"
           << "            std::size_t checked = 0;\n";
    for (const auto& port : graph.outputPorts()) {
        const auto mask = Oracle::mask(graph.valueWidth(port.value));
        driver << "            if (const auto output = expected.find(\"" << port.name
               << "\"); output != expected.end()) {\n"
               << "                const auto actual = std::uint64_t(model." << port.name << ") & "
               << mask << "ULL;\n"
               << "                if (actual != output->second) throw std::runtime_error(\""
               << name << ": " << port.name << " expected \" + std::to_string(output->second) + "
               << "\" got \" + std::to_string(actual));\n"
               << "                ++checked;\n"
               << "            }\n";
    }
    driver << "            if (checked != expected.size()) throw std::runtime_error(\"unknown workload output\");\n"
           << "        };\n        firrtl_memory_test::" << workload << ";\n    }\n}\n";
    simulate(design, artifact("firrtl-memory") / name, driver.str(), "top",
             std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "memory/workload.hpp");
}

void requireNoAddressCompare(const ::wolvrix::lib::core::Design& design, const std::string& name) {
    const auto graph = design.findGraph("top");
    for (const auto op : graph->operations()) {
        require(graph->opKind(op) != ::wolvrix::lib::dialect::grh::op::lt,
                name + " emitted a redundant memory address comparison");
    }
}
void aggregateAndClocks(const std::string& name) {
    auto result = read(std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "memory" / (name + ".fir"),
                       name == "chirrtl");
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
    auto restored = roundTrip(*result.design); valid(restored);
    const std::string_view trace = name == "masked" ? "maskTrace(check)"
        : name == "chirrtl" ? "chirrtlTrace(check)" : "multiClockTrace(check)";
    simulateMemoryTrace(restored, name, trace);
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
    const std::string trace = std::string(independent ? "independentTrace(" : "standardTrace(")
        + std::to_string(readLatency) + ", " + std::to_string(writeLatency)
        + ", \"" + policy + "\", check)";
    simulateMemoryTrace(restored, name, trace);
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
    simulate(restored, artifact("firrtl-memory") / "standard", R"CPP(
#include <stdexcept>
int main()
{
    for (int epoch = 0; epoch < 3; ++epoch) {
        GrhSIM_top model;
        model.init();
        model.addr = 2;
        model.mask = 1;
        model.ren = 1;
        model.wen = 1;
        model.data = 53;
        model.eval();
        model.clk = 1;
        model.eval();
        model.clk = 0;
        model.wen = 0;
        model.eval();
        model.clk = 1;
        model.eval();
        model.clk = 0;
        model.eval();
        model.clk = 1;
        model.eval();
        if (model.y != 53) throw std::runtime_error("delayed memory read or write");
    }
}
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

    const auto checkFourState = [](const wolvrix::lib::core::Graph& source) {
        const FourStateFixture fixture(source);
        const auto clock = source.inputPortValue("clk");
        const auto readEnable = source.inputPortValue("ren");
        const auto writeEnable = source.inputPortValue("wen");
        const auto address = source.inputPortValue("addr");
        const auto writeData = source.inputPortValue("data");
        const auto output = source.outputPortValue("y");
        require(clock && readEnable && writeEnable && address && writeData && output,
                "four-state memory fixture has a missing port");
        auto registers = fixture.initialRegisters();
        const auto cycle = [&](bool ren, bool wen, unsigned data) {
            const FourStateFixture::Inputs low{{clock, 0}, {readEnable, ren}, {writeEnable, wen},
                                                {address, 1}, {writeData, data}};
            auto high = low;
            high.at(clock) = 1;
            fixture.step(low, high, registers);
            return fixture.evaluate(output, high, registers);
        };
        const slang::SVInt initialWrite(8, 91, false);
        const slang::SVInt collidingWrite(8, 37, false);
        cycle(false, true, 91);
        cycle(true, false, 0);
        require(exactlyEqual(cycle(true, false, 0), initialWrite), "four-state delayed read");
        cycle(true, false, 0);
        require(exactlyEqual(cycle(true, true, 37), collidingWrite), "four-state collision read");
        require(exactlyEqual(cycle(true, false, 0), collidingWrite), "four-state delayed committed read");
        require(exactlyEqual(cycle(true, false, 0), collidingWrite), "four-state later committed read");
        cycle(false, false, 0);
        require(exactlyEqual(cycle(false, false, 0), collidingWrite), "four-state disabled read");
    };
    checkFourState(*result.design->findGraph("top"));
    checkFourState(graph);

    simulate(restored, artifact("firrtl-memory") / "four-state", R"CPP(
#include <stdexcept>
int main()
{
    GrhSIM_top model;
    model.init();
    const auto cycle = [&](bool ren, bool wen, unsigned data) {
        model.clk = 0;
        model.ren = ren;
        model.wen = wen;
        model.addr = 1;
        model.data = data;
        model.eval();
        model.clk = 1;
        model.eval();
        return model.y;
    };
    cycle(false, true, 91);
    cycle(true, false, 0);
    if (cycle(true, false, 0) != 91) throw std::runtime_error("defined delayed read");
    cycle(true, false, 0);
    if (cycle(true, true, 37) != 37) throw std::runtime_error("undefined collision read");
    if (cycle(true, false, 0) != 37) throw std::runtime_error("delayed committed read");
    if (cycle(true, false, 0) != 37) throw std::runtime_error("later committed read");
    cycle(false, false, 0);
    if (cycle(false, false, 0) != 37) throw std::runtime_error("undefined disabled read");
}
)CPP");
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
    simulate(restored, artifact("firrtl-memory") / "depth-one", R"CPP(
#include <stdexcept>
int main()
{
    GrhSIM_top model;
    model.init();
    const auto writeRead = [&](unsigned data, bool mask) {
        model.clk = 0;
        model.mode = 1;
        model.en = 1;
        model.mask = mask;
        model.data = data;
        model.eval();
        model.clk = 1;
        model.eval();
        model.mode = 0;
        model.eval();
        return model.y;
    };
    if (writeRead(93, true) != 93) throw std::runtime_error("depth-one readwriter");
    if (writeRead(17, false) != 93) throw std::runtime_error("mask-zero readwriter");
}
)CPP");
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
        simulate(restored, artifact("firrtl-memory") / (indexed ? "chirrtl-one-dynamic" : "chirrtl-one-fixed"), R"CPP(
#include <stdexcept>
int main()
{
    GrhSIM_top model;
    model.init();
    const auto cycle = [&](bool wen, unsigned data) {
        model.clk = 0;
        model.wen = wen;
        model.addr = 0;
        model.data = data;
        model.eval();
        model.clk = 1;
        model.eval();
        return model.y;
    };
    if (cycle(true, 93) != 93) throw std::runtime_error("depth-one CHIRRTL write");
    if (cycle(false, 17) != 93) throw std::runtime_error("depth-one CHIRRTL hold");
    if (cycle(true, 17) != 17) throw std::runtime_error("depth-one CHIRRTL overwrite");
}
)CPP");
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
    simulateMemoryTrace(restored, "bundle-rdwr", "bundleRdwrTrace(check)");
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
    simulate(restored, artifact("firrtl-memory") / "partial-array-port", R"CPP(
#include <stdexcept>
int main()
{
    GrhSIM_top model;
    model.init();
    const auto cycle = [&](bool wen, bool second, unsigned a, unsigned b, unsigned expected) {
        model.clk = 0;
        model.wen = wen;
        model.second = second;
        model.a = a;
        model.b = b;
        model.eval();
        model.clk = 1;
        model.eval();
        if (model.y != expected) throw std::runtime_error("partial array mport");
    };
    cycle(true, true, 3, 12, 0xc3);
    cycle(true, false, 5, 9, 0xc5);
    cycle(false, true, 15, 15, 0xc5);
}
)CPP");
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
    simulate(restored, artifact("firrtl-memory") / "synchronous-lane-rdwr", R"CPP(
#include <stdexcept>
int main()
{
    GrhSIM_top model;
    model.init();
    const auto cycle = [&](unsigned addr, bool we, unsigned lane, unsigned data,
                           unsigned shared, unsigned observed) {
        model.clk = 0;
        model.addr = addr;
        model.we = we;
        model.lane = lane;
        model.data = data;
        model.eval();
        model.clk = 1;
        model.eval();
        if (model.shared != shared || model.observed != observed)
            throw std::runtime_error("synchronous mport read/write mode or lane contents");
    };
    cycle(1, true, 0, 3, 0x00, 0x03);
    cycle(1, false, 0, 0, 0x03, 0x03);
    cycle(1, true, 1, 12, 0x00, 0xc3);
    cycle(1, true, 2, 15, 0xc3, 0xc3);
    cycle(2, false, 0, 0, 0x00, 0x00);
    cycle(1, false, 1, 0, 0xc3, 0xc3);
}
)CPP");
}
void largeSramConstantAnalysis() {
    auto result = text("memory-large-sram", R"FIR(    input clk : Clock
    input addr : UInt<17>
    input wen : UInt<1>
    input data : UInt<512>
    output out : UInt<512>
    smem m : UInt<512>[131072]
    when wen :
      write mport w = m[addr], clk
      connect w, data
    read mport r = m[addr], clk
    connect out, r
)FIR");
    require(result.success(), diagnostics(result));
    ::wolvrix::lib::core::SessionStore session;
    pass(*result.design, session, "constant-analysis", {"-semantics=2state"});
    const auto& graph = *result.design->findGraph("top");
    const auto operations = graph.operations();
    require(std::ranges::any_of(operations, [&](auto op) {
        return graph.opAttrRange(op).find("firrtl.memory") &&
            ::wolvrix::lib::dialect::grh::stateLogicalType(graph, op).width == 512 * 131072;
    }), "constant analysis lost the large SRAM");
    simulate(*result.design, artifact("firrtl-memory") / "large-sram", R"CPP(
#include <memory>
int main()
{
    auto model = std::make_unique<GrhSIM_top>();
    model->init();
    const auto cycle = [&] {
        model->clk = 0;
        model->eval();
        model->clk = 1;
        model->eval();
    };
    model->addr = 131071;
    cycle();
    if (model->out[7] != 0) return 1;
    model->data[7] = 0xbeef;
    model->wen = 1;
    cycle();
    model->wen = 0;
    model->addr = 0;
    cycle();
    if (model->out[7] != 0) return 1;
    model->addr = 131071;
    cycle();
    return model->out[7] == 0xbeef ? 0 : 1;
}
)CPP");
}

void test() {
    largeSramConstantAnalysis();
    partialArrayPort();
    synchronousLaneRdwr();
    bundleRdwr();
    fourState(); depthOne(); chirrtlDepthOne();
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
    auto restored = roundTrip(*result.design); valid(restored);
    simulate(restored, artifact("firrtl-memory") / "cmem", R"CPP(
#include <stdexcept>
int main()
{
    for (int epoch = 0; epoch < 3; ++epoch) {
        GrhSIM_top model;
        model.init();
        model.wen = 1;
        model.addr = 2;
        model.data = 53;
        model.eval();
        model.clk = 1;
        model.eval();
        if (model.y != 53) throw std::runtime_error("cmem indexed read or write");
    }
}
)CPP");
}
}
int main() { try { test(); return 0; } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; } }
