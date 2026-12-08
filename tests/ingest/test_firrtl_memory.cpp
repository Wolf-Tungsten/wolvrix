#include "firrtl_test_fixture.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <array>
#include "slang/numeric/SVInt.h"

namespace {
using namespace firrtl_test;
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
}
void test() {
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
}
}
int main() { try { test(); return 0; } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; } }
