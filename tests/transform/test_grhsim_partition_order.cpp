#include "core/attributes.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/grhsim-partition/partition.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {

using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace simplify = wolvrix::lib::transform::simplify;
namespace partition = wolvrix::lib::transform::partition;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

LogicalType logic(int32_t width = 1, std::vector<int64_t> shape = {})
{
    return {ValueType::Logic, width, false, LogicDomain::TwoState, std::move(shape)};
}

struct Result {
    OperationId operation;
    ValueId value;
};

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");

    Fixture() { design.markAsTop("top"); }

    ValueId input(std::string_view name, const LogicalType& type = logic())
    {
        const auto value = graph.createValue(graph.internSymbol(name), type);
        graph.bindInputPort(name, value);
        return value;
    }

    OperationId operation(OperationKind kind, std::string_view name,
                          std::initializer_list<ValueId> operands = {})
    {
        const auto operation = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto operand : operands)
            graph.addOperand(operation, operand);
        return operation;
    }

    Result produce(OperationKind kind, std::string_view name, const LogicalType& type,
                   std::initializer_list<ValueId> operands = {})
    {
        const auto op = operation(kind, name, operands);
        const auto value = graph.createValue(graph.internSymbol(std::string(name) + "_result"), type);
        graph.addResult(op, value);
        return {op, value};
    }

    Result edge(std::string_view name, ValueId clock)
    {
        const auto result = produce(sim::op::edgeDetect, name, logic(), {clock});
        graph.setAttr(result.operation, "edge", std::string("posedge"));
        graph.setAttr(result.operation, "prevInit", std::string("1'h0"));
        graph.setAttr(result.operation, "sampleScope", std::string("event-round"));
        graph.setAttr(result.operation, "historyUpdate", std::string("unconditional"));
        return result;
    }

    OperationId state(std::string_view name, const LogicalType& type, bool latch = false)
    {
        const auto op = operation(latch ? grh::op::latch : grh::op::registerDecl, name);
        grh::setStateLogicalType(graph, op, type);
        return op;
    }

    Result read(std::string_view name, std::string_view stateName, const LogicalType& type,
                bool latch = false, std::initializer_list<ValueId> indices = {})
    {
        const auto kind = latch ? grh::op::latchReadPort :
            (indices.size() ? grh::op::registerReadArrayPort : grh::op::registerReadPort);
        const auto result = produce(kind, name, type, indices);
        graph.setAttr(result.operation, latch ? "latchSymbol" : "regSymbol", std::string(stateName));
        return result;
    }

    OperationId write(std::string_view name, std::string_view stateName, int64_t order,
                      std::initializer_list<ValueId> operands,
                      OperationKind kind = sim::op::registerWritePort)
    {
        const auto op = operation(kind, name, operands);
        graph.setAttr(op, kind == sim::op::latchWritePort ? "latchSymbol" : "regSymbol",
                      std::string(stateName));
        graph.setAttr(op, "writerOrder", order);
        return op;
    }

    partition::Schedule order(std::vector<partition::Node> nodes, std::size_t threads = 4)
    {
        partition::Schedule schedule;
        schedule.cones = partition::classifyCones(graph, threads);
        partition::coarsenGraph(graph, schedule, threads);
        schedule.nodes = std::move(nodes);
        partition::orderGraph(graph, schedule, threads);
        const auto problems = partition::verifySchedule(graph, schedule, threads);
        require(problems.empty(), problems.empty() ? "" : problems.front());
        return schedule;
    }
};

partition::Node writerNode(Result edge, std::initializer_list<OperationId> members)
{
    return {partition::NodeKind::Write, {edge.operation}, members};
}

partition::Node latchNode(std::initializer_list<OperationId> members)
{
    return {partition::NodeKind::Write, {}, members};
}

partition::NodeId owner(const partition::Schedule& schedule, OperationId operation)
{
    for (partition::NodeId node = 0; node < schedule.nodes.size(); ++node) {
        const auto& members = schedule.nodes[node].members;
        if (std::ranges::find(members, operation) != members.end())
            return node;
    }
    return partition::noNode;
}

const partition::State& state(const partition::Schedule& schedule, OperationId declaration)
{
    const auto it = std::ranges::find(schedule.states, declaration, &partition::State::declaration);
    require(it != schedule.states.end(), "State is missing from activity metadata");
    return *it;
}

void testShiftChain()
{
    Fixture f;
    const auto clock = f.edge("edge", f.input("clk"));
    const auto enable = f.input("enable");
    const auto data = f.input("data", logic(8));
    const auto a = f.state("a", logic(8));
    const auto b = f.state("b", logic(8));
    const auto c = f.state("c", logic(8));
    const auto ra = f.read("read_a", "a", logic(8));
    const auto rb = f.read("read_b", "b", logic(8));
    const auto wa = f.write("write_a", "a", 0, {clock.value, enable, data});
    const auto wb = f.write("write_b", "b", 0, {clock.value, enable, ra.value});
    const auto wc = f.write("write_c", "c", 0, {clock.value, enable, rb.value});
    const auto schedule = f.order({
        writerNode(clock, {wa}), writerNode(clock, {wb, ra.operation}),
        writerNode(clock, {wc, rb.operation}),
    });
    require(schedule.compute == std::vector<partition::NodeId>{2, 1, 0},
            "Shift chain should schedule c, b, a");
    for (const auto declaration : {a, b, c})
        require(state(schedule, declaration).nba.empty(), "Shift chain must remain in-place");
    require(state(schedule, a).readers == std::vector<partition::NodeId>{1} &&
            state(schedule, b).readers == std::vector<partition::NodeId>{2},
            "Shift chain reader activity sets");
}

void testExchange()
{
    Fixture f;
    const auto clock = f.edge("edge", f.input("clk"));
    const auto enable = f.input("enable");
    const auto data = f.input("data", logic(8));
    const auto a = f.state("a", logic(8));
    const auto b = f.state("b", logic(8));
    const auto c = f.state("c", logic(8));
    const auto ra = f.read("read_a", "a", logic(8));
    const auto rb = f.read("read_b", "b", logic(8));
    const auto nextA = f.produce(grh::op::assign, "next_a", logic(8), {rb.value});
    const auto wa = f.write("write_a", "a", 0, {clock.value, enable, nextA.value});
    const auto wb = f.write("write_b", "b", 0, {clock.value, enable, ra.value});
    const auto wc = f.write("write_c", "c", 0, {clock.value, enable, data});
    const auto schedule = f.order({
        writerNode(clock, {wa, nextA.operation, rb.operation, wc}),
        writerNode(clock, {wb, ra.operation}),
    });
    const auto publish = owner(schedule, rb.operation);
    const auto writeB = owner(schedule, wb);
    const auto writeC = owner(schedule, wc);
    require(state(schedule, a).nba == std::vector<OperationId>{wa} && owner(schedule, wa) == partition::noNode,
            "Exchange should peel the first equal-width declaration");
    require(state(schedule, b).writers == std::vector<partition::NodeId>{writeB} &&
            state(schedule, c).writers == std::vector<partition::NodeId>{writeC},
            "Exchange must preserve unpeeled writes and their activity entries");
    require(schedule.nodes[publish].kind == partition::NodeKind::Combinational &&
            schedule.nodes[publish].members == std::vector<OperationId>{rb.operation, nextA.operation} &&
            schedule.nodes[writeC].members == std::vector<OperationId>{wc},
            "NBA must publish the complete private data slice and keep the remaining write");
    const auto publishEnable = owner(schedule, f.graph.valueDef(f.graph.opOperands(wa)[1]));
    require(schedule.compute == std::vector<partition::NodeId>{writeC, publish, writeB, publishEnable},
            "Each ready write must be emitted ahead of ready combinations");
}

void testCounter()
{
    Fixture f;
    const auto clock = f.edge("edge", f.input("clk"));
    const auto enable = f.input("enable");
    const auto one = f.produce(grh::op::constant, "one", logic(8));
    f.graph.setAttr(one.operation, "constValue", std::string("8'h01"));
    const auto q = f.state("q", logic(8));
    const auto read = f.read("read", "q", logic(8));
    const auto plus = f.produce(grh::op::add, "plus", logic(8), {read.value, one.value});
    const auto write = f.write("write", "q", 0, {clock.value, enable, plus.value});
    const auto schedule = f.order({writerNode(clock, {write, plus.operation, one.operation, read.operation})});
    require(state(schedule, q).nba.empty() && state(schedule, q).readers == std::vector<partition::NodeId>{0},
            "A counter remains in-place and activates its own node");
    const auto& members = schedule.nodes[0].members;
    require(members[2] == plus.operation && members[3] == write, "Private read and pure ops precede counter write");
}

void testEventSegments(bool interleaved)
{
    Fixture f;
    const auto a = f.edge("edge_a", f.input("clk_a"));
    const auto b = f.edge("edge_b", f.input("clk_b"));
    const auto enable = f.input("enable");
    const auto data = f.input("data", logic(8));
    const auto q = f.state("q", logic(8));
    const auto w1 = f.write("w1", "q", 0, {a.value, enable, data});
    const auto w2 = f.write("w2", "q", interleaved ? 2 : 1, {a.value, enable, data});
    const auto w3 = f.write("w3", "q", interleaved ? 1 : 2, {b.value, enable, data});
    const auto schedule = f.order({writerNode(b, {w3}), writerNode(a, {w2, w1})});
    const auto& qAccess = state(schedule, q);
    if (interleaved) {
        require(qAccess.writers.empty() && qAccess.nba == std::vector<OperationId>{w1, w3, w2},
                "Interleaved event gates require all writers to move to NBA in writerOrder");
    } else {
        require(qAccess.nba.empty() && qAccess.writers == std::vector<partition::NodeId>{0, 1},
                "Different gate segments activate one another");
        require(schedule.compute == std::vector<partition::NodeId>{1, 0} &&
                schedule.nodes[1].members == std::vector<OperationId>{w1, w2},
                "Event segments and intra-node writes follow writerOrder");
    }
}

void testWriterOrderCycle()
{
    Fixture f;
    const auto a = f.edge("edge_a", f.input("clock_a"));
    const auto b = f.edge("edge_b", f.input("clock_b"));
    const auto enable = f.input("enable");
    const auto data = f.input("data", logic(8));
    const auto p = f.state("p", logic(8));
    const auto q = f.state("q", logic(8));
    const auto pa = f.write("pa", "p", 0, {a.value, enable, data});
    const auto pb = f.write("pb", "p", 1, {b.value, enable, data});
    const auto qa = f.write("qa", "q", 1, {a.value, enable, data});
    const auto qb = f.write("qb", "q", 0, {b.value, enable, data});
    const auto schedule = f.order({writerNode(a, {pa, qa}), writerNode(b, {pb, qb})});
    require(state(schedule, p).nba == std::vector<OperationId>{pa, pb} && state(schedule, q).nba.empty(),
            "Peel one state when different states order shared write nodes in opposite directions");
    require(schedule.compute.size() == 4 && schedule.compute[0] == 1 && schedule.compute[1] == 0 &&
            schedule.nodes[0].members == std::vector<OperationId>{qa} &&
            schedule.nodes[1].members == std::vector<OperationId>{qb},
            "Remaining state must keep both nodes and take effect in writerOrder");
}

void testMultiplePeels()
{
    Fixture f;
    const auto clock = f.edge("edge", f.input("clock"));
    const auto enable = f.input("enable");
    const auto a = f.state("a", logic(8));
    const auto b = f.state("b", logic(8));
    const auto c = f.state("c", logic(8));
    const auto d = f.state("d", logic(8));
    const auto ra = f.read("read_a", "a", logic(8));
    const auto rb = f.read("read_b", "b", logic(8));
    const auto rc = f.read("read_c", "c", logic(8));
    const auto rd = f.read("read_d", "d", logic(8));
    const auto wa = f.write("write_a", "a", 0, {clock.value, enable, rb.value});
    const auto wb = f.write("write_b", "b", 0, {clock.value, enable, ra.value});
    const auto wc = f.write("write_c", "c", 0, {clock.value, enable, rd.value});
    const auto wd = f.write("write_d", "d", 0, {clock.value, enable, rc.value});
    const auto schedule = f.order({
        writerNode(clock, {wa, rb.operation}), writerNode(clock, {wb, ra.operation}),
        writerNode(clock, {wc, rd.operation}), writerNode(clock, {wd, rc.operation}),
    });
    require(state(schedule, a).nba == std::vector<OperationId>{wa} &&
            state(schedule, c).nba == std::vector<OperationId>{wc} &&
            state(schedule, b).nba.empty() && state(schedule, d).nba.empty(),
            "Independent write cycles must each peel the earlier state");
    const auto enablePublication = f.graph.valueDef(f.graph.opOperands(wa)[1]);
    require(f.graph.opOperands(wa)[1] == f.graph.opOperands(wc)[1],
            "Distinct peel iterations must reuse a shared NBA operand publication");
    require(schedule.compute == std::vector{
                owner(schedule, rb.operation), owner(schedule, wb),
                owner(schedule, enablePublication), owner(schedule, rd.operation), owner(schedule, wd)},
            "Compaction must preserve ready-write priority and publication creation order");
}

void testMemoryAndLatch()
{
    Fixture f;
    const auto edge = f.edge("edge", f.input("clock"));
    const auto enable = f.input("enable");
    const auto index = f.input("index");
    const auto data = f.input("data", logic(8));
    const auto mask = f.input("mask", logic(8));
    const auto memory = f.state("memory", logic(16, {2}));
    const auto latch = f.state("latch", logic(8), true);
    const auto read = f.read("read_memory", "memory", logic(8), false, {index});
    const auto w2 = f.write("memory_late", "memory", 4, {edge.value, enable, index, data, mask},
                            sim::op::registerWriteArrayMaskPort);
    const auto w1 = f.write("memory_early", "memory", 2, {edge.value, enable, index, data},
                            sim::op::registerWriteArrayPort);
    const auto lw = f.write("latch_write", "latch", 0, {enable, read.value, mask}, sim::op::latchWritePort);
    const auto schedule = f.order({writerNode(edge, {w2, w1}), latchNode({lw, read.operation})});
    require(state(schedule, memory).nba.empty() && state(schedule, latch).nba.empty(),
            "Multi-port memory and latch stay in-place");
    require(schedule.nodes[0].members == std::vector<OperationId>{w1, w2} &&
            schedule.nodes[1].members == std::vector<OperationId>{read.operation, lw} &&
            schedule.compute == std::vector<partition::NodeId>{1, 0},
            "Array read precedes both writes and latch enable stays a constant-true gate");
}

void testPeelingPriority(bool arrayFirst)
{
    Fixture f;
    const auto edge = f.edge("edge", f.input("clock"));
    const auto index = f.input("index");
    const auto dataA = f.input("data_a", arrayFirst ? logic() : logic(8));
    const auto dataB = f.input("data_b", arrayFirst ? logic(8) : logic());
    const auto a = f.state("a", arrayFirst ? logic(2, {2}) : logic(8));
    const auto b = f.state("b", arrayFirst ? logic(8) : logic());
    const auto ra = arrayFirst ? f.read("read_a", "a", logic(), false, {index}) :
        f.read("read_a", "a", logic(8));
    const auto rb = f.read("read_b", "b", arrayFirst ? logic(8) : logic());
    const auto wideRead = arrayFirst ? rb : ra;
    const auto reduced = f.produce(grh::op::reduceOr, "reduce", logic(), {wideRead.value});
    const auto wa = arrayFirst ?
        f.write("write_a", "a", 0, {edge.value, reduced.value, index, dataA}, sim::op::registerWriteArrayPort) :
        f.write("write_a", "a", 0, {edge.value, rb.value, dataA});
    const auto wb = f.write("write_b", "b", 0, {edge.value, arrayFirst ? ra.value : reduced.value, dataB});
    const auto schedule = f.order(arrayFirst ?
        std::vector{writerNode(edge, {wa, reduced.operation, rb.operation}), writerNode(edge, {wb, ra.operation})} :
        std::vector{writerNode(edge, {wa, rb.operation}), writerNode(edge, {wb, reduced.operation, ra.operation})});
    require(state(schedule, a).nba.empty() && state(schedule, b).nba == std::vector<OperationId>{wb},
            arrayFirst ? "Prefer peeling a scalar even when the array is narrower" :
                         "Prefer the narrower scalar even when it was declared later");
}

void testHeldPublication()
{
    Fixture f;
    const auto a = f.edge("edge_a", f.input("clock_a"));
    const auto b = f.edge("edge_b", f.input("clock_b"));
    const auto enable = f.input("enable");
    const auto datum = f.input("data", logic(8));
    const auto q = f.state("q", logic(8));
    const auto import = f.operation(grh::op::dpicImport, "foreign");
    f.graph.setAttr(import, "argsName", std::vector<std::string>{"d"});
    f.graph.setAttr(import, "argsDirection", std::vector<std::string>{"input"});
    f.graph.setAttr(import, "argsWidth", std::vector<int64_t>{8});
    f.graph.setAttr(import, "argsSigned", std::vector<bool>{false});
    f.graph.setAttr(import, "hasReturn", true);
    f.graph.setAttr(import, "returnWidth", int64_t{8});
    f.graph.setAttr(import, "returnSigned", false);
    const auto call = f.produce(sim::op::dpicCall, "call", logic(8), {a.value, enable, datum});
    f.graph.setAttr(call.operation, "targetImportSymbol", std::string("foreign"));
    f.graph.setAttr(call.operation, "procKind", std::string("always"));
    f.graph.setAttr(call.operation, "hasTiming", true);
    f.graph.setAttr(call.operation, "eventDriven", true);
    const auto w1 = f.write("w1", "q", 0, {a.value, enable, call.value});
    const auto w2 = f.write("w2", "q", 1, {b.value, enable, call.value});
    const auto w3 = f.write("w3", "q", 2, {a.value, enable, call.value});
    const auto m1 = simplify::evaluateModel(f.graph, 1);
    const std::vector<partition::Node> nodes{
        {partition::NodeKind::Call, {a.operation}, {call.operation}}, writerNode(a, {w1, w3}), writerNode(b, {w2})
    };
    auto singleThread = f.design.clone();
    auto& singleGraph = *singleThread.findGraph("top");
    partition::Schedule singleSchedule;
    singleSchedule.cones = partition::classifyCones(singleGraph, 1);
    partition::coarsenGraph(singleGraph, singleSchedule, 1);
    for (const auto& node : nodes) {
        partition::Node remapped{node.kind, {}, {}};
        for (const auto gate : node.gate)
            remapped.gate.push_back(singleGraph.findOperation(f.graph.operationDisplayName(gate)));
        for (const auto member : node.members)
            remapped.members.push_back(singleGraph.findOperation(f.graph.operationDisplayName(member)));
        singleSchedule.nodes.push_back(std::move(remapped));
    }
    partition::orderGraph(singleGraph, singleSchedule, 1);
    partition::publishSchedule(singleGraph, singleSchedule);

    const auto schedule = f.order(nodes);
    const auto callNode = owner(schedule, call.operation);
    const auto value = f.graph.opOperands(w1)[2];
    const auto publication = f.graph.valueDef(value);
    const auto publishNode = owner(schedule, publication);
    const auto publishedEnable = f.graph.opOperands(w1)[1];
    const auto enableProducer = f.graph.valueDef(publishedEnable);
    const auto enableNode = owner(schedule, enableProducer);
    require(state(schedule, q).nba == std::vector<OperationId>{w1, w2, w3}, "Interleaved held writes peel");
    require(f.graph.opOperands(w2)[2] == value && f.graph.opOperands(w3)[2] == value,
            "Multiple NBA writers use the same held-result publication");
    require(f.graph.opKind(publication) == grh::op::assign &&
            f.graph.opOperands(publication).front() == call.value &&
            schedule.nodes[publishNode].kind == partition::NodeKind::Combinational &&
            std::ranges::find(schedule.compute, callNode) < std::ranges::find(schedule.compute, publishNode),
            "Held result is published by a combinational node after its call");
    require(enableProducer && f.graph.opOperands(enableProducer).front() == enable &&
            schedule.nodes[enableNode].kind == partition::NodeKind::Combinational &&
            f.graph.opOperands(w2)[1] == publishedEnable && f.graph.opOperands(w3)[1] == publishedEnable,
            "Direct input is published once for all NBA writers");
    require(simplify::evaluateModel(f.graph, 1) == m1, "Publication is charged in M2 without changing M1");

    partition::publishSchedule(f.graph, schedule);
    const auto first = StoreJson().storeToString(f.design);
    require(first.has_value(), "Serialize stage-two checkpoint with an NBA publication");
    auto loaded = LoadJson().load(*first);
    const auto& graph = *loaded.findGraph("top");
    const auto reloaded = partition::readSchedule(graph);
    const auto problems = partition::verifySchedule(graph, reloaded, 1);
    require(problems.empty(), problems.empty() ? "" : problems.front());
    require(reloaded.nodes[publishNode].members.size() == 1 &&
            graph.opOperands(reloaded.nodes[publishNode].members.front()).front() == graph.findValue("call_result"),
            "Reloaded NBA publication must refer to the held result");
    const auto second = StoreJson().storeToString(singleThread);
    require(second == first, "NBA publication must be deterministic across thread counts");
}

} // namespace

int main()
{
    try {
        testShiftChain();
        testExchange();
        testCounter();
        testEventSegments(false);
        testEventSegments(true);
        testWriterOrderCycle();
        testMultiplePeels();
        testMemoryAndLatch();
        testPeelingPriority(false);
        testPeelingPriority(true);
        testHeldPublication();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
