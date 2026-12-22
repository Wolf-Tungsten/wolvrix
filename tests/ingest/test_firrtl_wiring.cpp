#include "firrtl_emit_fixture.hpp"

#include <iostream>

namespace {
using namespace firrtl_test;

const std::string source = R"({"class":"firrtl.passes.wiring.SourceAnnotation","target":"~top|Producer>payload.data[1]","pin":"p"})";
const std::string sink = R"({"class":"firrtl.passes.wiring.SinkAnnotation","target":"~|Consumer>bus[0]","pin":"p"})";
const std::string modules = R"(
  module Producer :
    input x : UInt<4>
    wire payload : { data : UInt<4>[2] }
    connect payload.data[0], UInt<4>(0)
    connect payload.data[1], x
  module Consumer :
    output y : UInt<4>
    wire bus : UInt<4>[2]
    connect bus[0], UInt<4>(7)
    connect bus[1], UInt<4>(0)
    connect y, bus[0]
  module Wrapper :
    output z : UInt<4>
    inst c of Consumer
    connect z, c.y
  public module top :
    input a : UInt<4>
    output y : UInt<4>
    output z : UInt<4>
    wire _wiring_0 : UInt<4>
    connect _wiring_0, UInt<4>(1)
    inst p of Producer
    inst w of Wrapper
    connect p.x, a
    connect y, w.z
    connect z, _wiring_0
)";

auto ingestCase(const std::string& annotations, const std::string& body = modules) {
    const auto path = artifact("firrtl-wiring") / "case.fir";
    std::ofstream(path) << "FIRRTL version 6.0.0\ncircuit top :%[[\n" << annotations << "\n]]" << body;
    return read(path, false);
}

void reject(const std::string& annotations, std::string_view reason, const std::string& body = modules) {
    auto result = ingestCase(annotations, body);
    require(!result.success() && !result.design, "unexpected wiring success: " + annotations);
    for (const auto& d : result.diagnostics)
        if (d.location && d.location->line && d.message.find(reason) != std::string::npos) return;
    throw std::runtime_error(std::string(reason) + ": " + diagnostics(result));
}

void test() {
    const auto pair = sink + ",\n" + source;
    auto result = ingestCase(pair + R"(,{"class":"firrtl.passes.wiring.SinkAnnotation","target":"~|top>z","pin":"p"})");
    require(result.success(), diagnostics(result));
    ::wolvrix::lib::core::SessionStore session;
    pass(*result.design, session, "hier-flatten");
    Oracle oracle(*result.design->findGraph("top"));
    for (unsigned i = 0; i < 16; ++i) {
        require(oracle.output("y", {{"a", i}}) == i, "cross-module vector sink lost its last driver");
        require(oracle.output("z", {{"a", i}}) == i, "common ancestor fanout failed");
    }
    auto aggregate = ingestCase(R"(
        {"class":"firrtl.passes.wiring.SourceAnnotation","target":"~|top>packet","pin":"aggregate"},
        {"class":"firrtl.passes.wiring.SinkAnnotation","target":"~|Leaf>incoming","pin":"aggregate"}
    )", R"(
  module Leaf :
    output y : UInt<4>
    wire incoming : {data : UInt<4>, valid : UInt<1>}
    invalidate incoming
    connect y, mux(incoming.valid, incoming.data, UInt<4>(0))
  public module top :
    input a : UInt<4>
    output y : UInt<4>
    wire packet : {data : UInt<4>, valid : UInt<1>}
    connect packet.data, a
    connect packet.valid, UInt<1>(1)
    inst leaf of Leaf
    connect y, leaf.y
)");
    require(aggregate.success(), diagnostics(aggregate));
    ::wolvrix::lib::core::SessionStore aggregateSession;
    pass(*aggregate.design, aggregateSession, "hier-flatten");
    Oracle aggregateOracle(*aggregate.design->findGraph("top"));
    require(aggregateOracle.output("y", {{"a", 13}}) == 13, "aggregate sink retained its invalid default");

    reject(pair + R"(,{"class":"firrtl.passes.wiring.SinkAnnotation","target":"~|Consumer>bus","pin":"p"})",
           "overlapping wiring sinks");
    reject(sink + R"(,{"class":"firrtl.passes.wiring.SourceAnnotation","target":"~|Producer>missing","pin":"p"})",
           "unknown wiring source");
    reject(sink, "missing wiring source");
    reject(source, "missing wiring sink");
    reject(pair + "," + source, "duplicate wiring source");
    reject(pair + "," + sink, "multiple wiring drivers");
    reject(pair, "ambiguous wiring instance", modules + "    inst another of Wrapper\n");
    auto wrong = modules;
    wrong.replace(wrong.find("bus : UInt<4>"), 13, "bus : UInt<5>");
    reject(pair, "matching element widths", wrong);
    auto invalid = sink;
    invalid.replace(invalid.find("bus[0]"), 6, "bus[2]");
    reject(source + "," + invalid, "invalid wiring vector index");
}
}

int main() {
    try { test(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    return 0;
}
