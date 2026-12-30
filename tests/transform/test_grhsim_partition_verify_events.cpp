#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <initializer_list>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform::partition;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace transform = wolvrix::lib::transform;
namespace simplify = transform::simplify;

struct Result {
    OperationId operation;
    ValueId value;
};

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    const ValueId enable = input("enable");
    const ValueId data = input("data");

    Fixture() { design.markAsTop("top"); }

    ValueId value(std::string_view name)
    {
        return graph.createValue(graph.internSymbol(name),
                                 {ValueType::Logic, 1, false, LogicDomain::TwoState});
    }

    ValueId input(std::string_view name)
    {
        const auto id = value(name);
        graph.bindInputPort(name, id);
        return id;
    }

    OperationId operation(OperationKind kind, std::string_view name,
                          std::initializer_list<ValueId> operands = {})
    {
        const auto id = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto operand : operands)
            graph.addOperand(id, operand);
        return id;
    }

    Result produce(OperationKind kind, std::string_view name,
                   std::initializer_list<ValueId> operands = {})
    {
        const auto id = operation(kind, name, operands);
        const auto result = value(std::string(name) + "_result");
        graph.addResult(id, result);
        return {id, result};
    }

    Result edge(std::string_view name, ValueId clock)
    {
        const auto detector = produce(sim::op::edgeDetect, name, {clock});
        graph.setAttr(detector.operation, "edge", std::string("posedge"));
        graph.setAttr(detector.operation, "prevInit", std::string("1'h0"));
        graph.setAttr(detector.operation, "sampleScope", std::string("event-round"));
        graph.setAttr(detector.operation, "historyUpdate", std::string("unconditional"));
        return detector;
    }

    OperationId state(std::string_view name, bool latch = false)
    {
        const auto id = operation(latch ? grh::op::latch : grh::op::registerDecl, name);
        grh::setStateLogicalType(graph, id, {ValueType::Logic, 1, false, LogicDomain::TwoState});
        return id;
    }

    OperationId write(std::string_view name, std::string_view stateName, ValueId fire, ValueId datum,
                      int64_t order = 0)
    {
        const auto id = operation(sim::op::registerWritePort, name, {fire, enable, datum});
        graph.setAttr(id, "regSymbol", std::string(stateName));
        graph.setAttr(id, "writerOrder", order);
        return id;
    }

    OperationId latchWrite(std::string_view name, std::string_view stateName, ValueId datum)
    {
        const auto id = operation(sim::op::latchWritePort, name, {enable, datum, enable});
        graph.setAttr(id, "latchSymbol", std::string(stateName));
        graph.setAttr(id, "writerOrder", int64_t{0});
        return id;
    }

    OperationId task(std::string_view name, ValueId fire, ValueId argument,
                     std::string_view taskName = "display")
    {
        const auto id = operation(sim::op::systemTask, name, {fire, enable, argument});
        graph.setAttr(id, "name", std::string(taskName));
        graph.setAttr(id, "procKind", std::string("always"));
        graph.setAttr(id, "hasTiming", true);
        graph.setAttr(id, "eventDriven", true);
        return id;
    }

    Schedule schedule(std::vector<Node> nodes, std::vector<State> states = {})
    {
        Schedule result;
        result.cones = classifyConesForAnalysis(graph, 1, false);
        result.nodes = std::move(nodes);
        result.states = std::move(states);
        result.compute.resize(result.nodes.size());
        std::iota(result.compute.begin(), result.compute.end(), NodeId{0});
        return result;
    }
};

Node writer(std::initializer_list<OperationId> members, Gate gate = {})
{
    return {NodeKind::Write, std::move(gate), members};
}

void accept(const Fixture& fixture, const Schedule& schedule, std::string_view name)
{
    const auto report = verifyScheduleEvents(fixture.graph, schedule);
    if (report.diagnostics.empty() && std::ranges::all_of(report.counts, [](auto count) { return count == 0; }))
        return;
    for (const auto& issue : report.diagnostics)
        std::cerr << issue << '\n';
    throw std::runtime_error(std::string(name) + ": verifier rejected a legal schedule");
}

void expect(const EventVerification& report, std::string_view prefix, NodeId node,
            std::initializer_list<std::string_view> details)
{
    const auto location = node == noNode ? "sn=NBA" : "sn=" + std::to_string(node);
    if (std::ranges::any_of(report.diagnostics, [&](const auto& issue) {
            return issue.starts_with(prefix) && issue.find(location) != std::string::npos &&
                   std::ranges::all_of(details, [&](const auto detail) {
                       return issue.find(detail) != std::string::npos;
                   });
        }))
        return;
    for (const auto& issue : report.diagnostics)
        std::cerr << issue << '\n';
    throw std::runtime_error("Expected " + std::string(prefix) + " at " + location);
}

void testEventAnalysisReuse()
{
    Fixture f;
    const auto a = f.edge("edge_a", f.input("clk_a"));
    const auto b = f.edge("edge_b", f.input("clk_b"));
    f.state("x");
    f.state("y");
    const auto x = f.write("write_x", "x", a.value, f.data);
    const auto y = f.write("write_y", "y", b.value, f.data);
    const auto identities = collectDetectorIdentities(f.graph);
    auto cones = classifyConesForAnalysis(f.graph, 2, false);
    auto first = analyzeEvents(f.graph, cones, &identities);
    const auto original = first.eventCount();
    if (!first.find(x) || !first.find(y)) throw std::runtime_error("missing compute writers");
    std::vector<EventId> demand{first.find(x)->selfEvent};
    const std::vector<std::pair<std::size_t, EventId>> extra{{0, first.find(y)->selfEvent}};
    first.joinEvents(extra, demand);
    const auto second = analyzeEvents(f.graph, cones, &identities);
    if (first.eventCount() <= original || second.eventCount() != original)
        throw std::runtime_error("event joins leaked across analysis instances");

    auto copy = cones;
    copy.operations.erase(x);
    auto stale = x;
    ++stale.generation;
    copy.operations.emplace(stale, Cone::Compute);
    if (analyzeEvents(f.graph, copy, &identities).find(x) ||
        !analyzeEvents(f.graph, cones, &identities).find(x))
        throw std::runtime_error("stale generation or changed ownership reused");
    const auto priorSize = first.operationOrder().size();
    f.produce(grh::op::bitNot, "later", {f.data});
    if (analyzeEvents(f.graph, cones, &identities).operationOrder().size() != priorSize + 1)
        throw std::runtime_error("topological order survived graph mutation");
}

void testFiniteFanout()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto reset = fixture.edge("reset_edge", fixture.input("reset"));
    const auto both = fixture.produce(grh::op::bitOr, "either", {clock.value, reset.value});
    const auto data = fixture.produce(grh::op::bitNot, "shared", {fixture.data});
    const auto a = fixture.state("a");
    const auto b = fixture.state("b");
    const auto left = fixture.write("clock_only", "a", clock.value, data.value);
    const auto right = fixture.write("with_reset", "b", both.value, data.value);
    const Gate gates{clock.operation, reset.operation};
    auto schedule = fixture.schedule({{NodeKind::Combinational, {}, {data.operation}},
                                      writer({left}, {clock.operation}), writer({right}, gates)},
                                     {{a, {}, {1}, {}}, {b, {}, {2}, {}}});
    schedule.partitionMode = PartitionMode::EventTwoLayer;
    schedule.capacity = 3;
    schedule.units = {data.operation, left, right};
    schedule.semanticOwners = {0, 1, 2};
    schedule.nodes[0].snEvent = Event{EventKind::Gate, gates};
    schedule.nodes[1].snEvent = Event{EventKind::Gate, {clock.operation}};
    schedule.nodes[2].snEvent = Event{EventKind::Gate, gates};
    accept(fixture, schedule, "pure fanout must cover both finite reader events");
    schedule.nodes[0].snEvent = schedule.nodes[1].snEvent;
    expect(verifyScheduleEvents(fixture.graph, schedule), "rule 1:", 0, {"stored_sn_event"});

    const auto mixed = fixture.schedule({writer({data.operation, left, right}, gates)},
                                        {{a, {}, {0}, {}}, {b, {}, {0}, {}}});
    expect(verifyScheduleEvents(fixture.graph, mixed), "rule 1:", 0, {"clock_only", "with_reset"});
}

void testOrderedSuffixCone()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto state = fixture.state("q");
    const auto read = fixture.produce(grh::op::registerReadPort, "read_q");
    fixture.graph.setAttr(read.operation, "regSymbol", std::string("q"));
    const auto next = fixture.produce(grh::op::bitNot, "next_q", {read.value});
    const auto first = fixture.write("first_write", "q", clock.value, next.value);
    const auto second = fixture.write("second_write", "q", clock.value, fixture.data, 1);
    auto schedule = fixture.schedule({{NodeKind::Combinational, {}, {read.operation, next.operation}}},
                                     {{state, {0}, {}, {first, second}}});
    schedule.simThreads = 4;
    schedule.cacheGroups = 2;
    accept(fixture, schedule, "two ordered writes share a state after its old-value cone");
    std::swap(schedule.states[0].nba[0], schedule.states[0].nba[1]);
    expect(verifyScheduleEvents(fixture.graph, schedule), "rule 3:", noNode, {"nba-suffix", "second_write"});
}

void testSameEvent()
{
    Fixture fixture;
    const auto clock = fixture.input("clk");
    const auto primary = fixture.edge("primary_edge", clock);
    const auto alias = fixture.produce(grh::op::assign, "clk_alias", {clock});
    const auto equivalent = fixture.edge("alias_edge", alias.value);
    const auto reset = fixture.edge("reset_edge", fixture.input("reset"));
    const auto state = fixture.state("q");
    const auto first = fixture.write("first_write", "q", primary.value, fixture.data);
    const auto second = fixture.write("second_write", "q", equivalent.value, fixture.data, 1);
    auto schedule = fixture.schedule({writer({first, second}, {primary.operation})}, {{state, {}, {0}, {}}});
    accept(fixture, schedule, "same canonical event through a clock alias");

    fixture.graph.replaceOperand(second, 0, reset.value);
    schedule = fixture.schedule({writer({first, second}, {primary.operation})}, {{state, {}, {0}, {}}});
    expect(verifyScheduleEvents(fixture.graph, schedule), "rule 1:", 0,
           {"second_write", "posedge clk", "posedge reset"});
}

void testRule2Subset()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto reset = fixture.edge("reset_edge", fixture.input("reset"));
    const auto both = fixture.produce(grh::op::bitOr, "clock_or_reset", {clock.value, reset.value});
    const auto computed = fixture.produce(grh::op::bitNot, "computed", {fixture.data});
    const auto forwarded = fixture.produce(grh::op::assign, "forwarded", {computed.value});
    const auto sourceState = fixture.state("source_q");
    const auto sinkState = fixture.state("sink_q");
    const auto source = fixture.write("source_write", "source_q", clock.value, fixture.data);
    const auto sink = fixture.write("sink_write", "sink_q", clock.value, forwarded.value);
    const Node forwardingNode{NodeKind::Combinational, {}, {forwarded.operation}};
    const std::vector<State> states{{sourceState, {}, {0}, {}}, {sinkState, {}, {2}, {}}};
    accept(fixture, fixture.schedule({writer({computed.operation, source}, {clock.operation}),
                                      forwardingNode, writer({sink}, {clock.operation})}, states),
           "a pure supernode inherits its downstream event through reverse DAG propagation");

    fixture.graph.replaceOperand(source, 0, both.value);
    accept(fixture, fixture.schedule({writer({computed.operation, source}, {clock.operation, reset.operation}),
                                      forwardingNode, writer({sink}, {clock.operation})}, states),
           "a destination event is a strict subset of the producer event");
}

void testRule2Top()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto computed = fixture.produce(grh::op::bitNot, "computed", {fixture.data});
    const auto reg = fixture.state("q");
    const auto latch = fixture.state("held", true);
    const auto clocked = fixture.write("clocked_write", "q", clock.value, fixture.data);
    const auto ungated = fixture.latchWrite("latch_write", "held", computed.value);
    auto schedule = fixture.schedule({writer({computed.operation, clocked}, {clock.operation}), writer({ungated})},
                                     {{reg, {}, {0}, {}}, {latch, {}, {1}, {}}});
    const auto serial = verifyScheduleEvents(fixture.graph, schedule, 1);
    const auto parallel = verifyScheduleEvents(fixture.graph, schedule, 1, 4);
    expect(parallel, "rule 2:", 0, {"sn=1", "computed"});
    if (serial.diagnostics != parallel.diagnostics || serial.counts != parallel.counts ||
        serial.reasons != parallel.reasons || serial.topToGate != parallel.topToGate ||
        serial.legacyTopToGate != parallel.legacyTopToGate ||
        serial.legacyTopToGateViolations != parallel.legacyTopToGateViolations)
        throw std::runtime_error("Parallel event verification changed diagnostics or coverage");

    fixture.graph.replaceOperand(clocked, 2, computed.value);
    schedule = fixture.schedule({writer({computed.operation, ungated}), writer({clocked}, {clock.operation})},
                                {{reg, {}, {1}, {}}, {latch, {}, {0}, {}}});
    accept(fixture, schedule, "top contains every edge event");
    const auto report = verifyScheduleEvents(fixture.graph, schedule);
    if (report.topToGate != 1 || report.legacyTopToGateViolations != 0)
        throw std::runtime_error("A top-to-gate edge must be counted as legal");
}

enum class ExternalSink { Port, OutputCone, EventCone, DelayedDisplay };

void testRule2ExternalSink(ExternalSink sink)
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto computed = fixture.produce(grh::op::bitNot, "computed", {fixture.data});
    const auto state = fixture.state("q");
    const auto clocked = fixture.write("clocked_write", "q", clock.value, computed.value);
    std::vector<Node> nodes{writer({computed.operation, clocked}, {clock.operation})};
    switch (sink) {
    case ExternalSink::Port:
        fixture.graph.bindOutputPort("output", computed.value);
        break;
    case ExternalSink::OutputCone: {
        const auto output = fixture.produce(grh::op::bitNot, "output_logic", {computed.value});
        fixture.graph.bindOutputPort("output", output.value);
        break;
    }
    case ExternalSink::EventCone:
        fixture.edge("computed_edge", computed.value);
        break;
    case ExternalSink::DelayedDisplay: {
        const auto delayed = fixture.task("delayed", clock.value, computed.value, "strobe");
        nodes.push_back({NodeKind::Call, {clock.operation}, {delayed}});
        break;
    }
    }
    const auto schedule = fixture.schedule(std::move(nodes), {{state, {}, {0}, {}}});
    const auto report = verifyScheduleEvents(fixture.graph, schedule);
    const auto reason = sink == ExternalSink::EventCone ? "event_cone" :
                        sink == ExternalSink::DelayedDisplay ? "delayed_display" : "output_cone_or_port";
    expect(report, "rule 2:", 0, {"computed", reason, "event=⊤"});
}

void testRule2Dpi()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto import = fixture.operation(grh::op::dpicImport, "foreign");
    fixture.graph.setAttr(import, "argsName", std::vector<std::string>{"data"});
    fixture.graph.setAttr(import, "argsDirection", std::vector<std::string>{"input"});
    fixture.graph.setAttr(import, "argsWidth", std::vector<int64_t>{1});
    fixture.graph.setAttr(import, "argsSigned", std::vector<bool>{false});
    fixture.graph.setAttr(import, "hasReturn", true);
    fixture.graph.setAttr(import, "returnWidth", int64_t{1});
    fixture.graph.setAttr(import, "returnSigned", false);
    const auto call = fixture.produce(sim::op::dpicCall, "call", {clock.value, fixture.enable, fixture.data});
    fixture.graph.setAttr(call.operation, "targetImportSymbol", std::string("foreign"));
    fixture.graph.setAttr(call.operation, "procKind", std::string("always"));
    fixture.graph.setAttr(call.operation, "hasTiming", true);
    fixture.graph.setAttr(call.operation, "eventDriven", true);
    const auto state = fixture.state("q");
    const auto sink = fixture.write("sink_write", "q", clock.value, call.value);
    const Node callNode{NodeKind::Call, {clock.operation}, {call.operation}};
    accept(fixture, fixture.schedule({callNode, writer({sink}, {clock.operation})},
                                     {{state, {}, {1}, {}}}),
           "event-driven DPI result can feed a same-event writer");

    const auto topState = fixture.state("held", true);
    const auto topSink = fixture.latchWrite("latch_write", "held", call.value);
    accept(fixture, fixture.schedule({callNode, writer({sink}, {clock.operation}), writer({topSink})},
                                     {{state, {}, {1}, {}}, {topState, {}, {2}, {}}}),
           "event-driven DPI result is exempt from rule 2 even for a top consumer");
}

void testOrdering()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto state = fixture.state("q");
    const auto read = fixture.produce(grh::op::registerReadPort, "read_q");
    fixture.graph.setAttr(read.operation, "regSymbol", std::string("q"));
    const auto inverted = fixture.produce(grh::op::bitNot, "inverted_q", {read.value});
    const auto first = fixture.write("first_write", "q", clock.value, inverted.value);
    const auto second = fixture.write("second_write", "q", clock.value, fixture.data, 1);
    const auto firstTask = fixture.task("first_task", clock.value, fixture.data);
    const auto secondTask = fixture.task("second_task", clock.value, fixture.data);
    const Node firstCall{NodeKind::Call, {clock.operation}, {firstTask}};
    const Node secondCall{NodeKind::Call, {clock.operation}, {secondTask}};
    const auto ordered = fixture.schedule(
        {{NodeKind::Combinational, {}, {read.operation}}, {NodeKind::Combinational, {}, {inverted.operation}},
         writer({first}, {clock.operation}), writer({second}, {clock.operation}), firstCall, secondCall},
        {{state, {0}, {2, 3}, {}}});
    accept(fixture, ordered, "all four dependency edge types point forward");

    auto broken = ordered;
    broken.compute = {1, 2, 0, 3, 4, 5};
    auto report = verifyScheduleEvents(fixture.graph, broken);
    expect(report, "rule 3:", 0, {"data", "read_q"});
    expect(report, "rule 3:", 0, {"read-before-write", "read_q"});

    broken = ordered;
    std::swap(broken.compute[2], broken.compute[3]);
    std::swap(broken.compute[4], broken.compute[5]);
    report = verifyScheduleEvents(fixture.graph, broken);
    expect(report, "rule 3:", 2, {"writer-order", "first_write"});
    expect(report, "rule 3:", 4, {"external-effect-order", "first_task"});

    broken = ordered;
    broken.states[0].readers.clear();
    expect(verifyScheduleEvents(fixture.graph, broken), "activation:", 0, {"reader-set"});

    const auto combined = fixture.schedule(
        {writer({read.operation, inverted.operation, first, second}, {clock.operation}), firstCall, secondCall},
        {{state, {0}, {0}, {}}});
    accept(fixture, combined, "in-place state access follows member order");
    broken = combined;
    broken.nodes[0].members = {second, read.operation, inverted.operation, first};
    report = verifyScheduleEvents(fixture.graph, broken);
    expect(report, "rule 3:", 0, {"read-before-write", "read_q"});
    expect(report, "rule 3:", 0, {"writer-order", "first_write"});
}

void testNbaSuffix()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto state = fixture.state("q");
    const auto first = fixture.write("first_write", "q", clock.value, fixture.data);
    const auto second = fixture.write("second_write", "q", clock.value, fixture.data, 1);
    auto schedule = fixture.schedule({writer({first}, {clock.operation})}, {{state, {}, {0}, {second}}});
    accept(fixture, schedule, "NBA contains the final writer");

    schedule.nodes[0].members = {second};
    schedule.states[0].nba = {first};
    expect(verifyScheduleEvents(fixture.graph, schedule), "rule 3:", 0, {"nba-suffix", "first_write"});
}

void testOwnership()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto state = fixture.state("q");
    const auto live = fixture.write("live_write", "q", clock.value, fixture.data);
    const auto dead = fixture.produce(grh::op::bitNot, "dead", {fixture.data});
    const auto anotherDead = fixture.produce(grh::op::bitNot, "another_dead", {fixture.data});
    const auto schedule = fixture.schedule({writer({live}, {clock.operation})}, {{state, {}, {0}, {}}});
    accept(fixture, schedule, "dead Compute operation stays outside supernodes");

    auto broken = schedule;
    broken.nodes[0].members.insert(broken.nodes[0].members.begin(), dead.operation);
    expect(verifyScheduleEvents(fixture.graph, broken), "ownership:", 0, {"dead"});

    broken.states[0].writers.clear();
    broken.nodes[0].members.insert(broken.nodes[0].members.begin(), anotherDead.operation);
    const auto report = verifyScheduleEvents(fixture.graph, broken, 1);
    if (report.diagnostics.size() != 2 ||
        report.counts[static_cast<std::size_t>(EventCheck::Ownership)] != 2 ||
        report.counts[static_cast<std::size_t>(EventCheck::Activation)] != 1)
        throw std::runtime_error("Limiting diagnostic examples must retain counts from all checks");
}

void testCopies()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto state = fixture.state("q");
    const auto original = fixture.produce(grh::op::bitNot, "original", {fixture.data});
    const auto replica = fixture.produce(grh::op::bitNot, "replica", {fixture.data});
    const auto first = fixture.write("first_write", "q", clock.value, original.value);
    const auto second = fixture.write("second_write", "q", clock.value, replica.value, 1);
    auto schedule = fixture.schedule({writer({original.operation, first}, {clock.operation}),
                                      writer({replica.operation, second}, {clock.operation})},
                                     {{state, {}, {0, 1}, {}}});
    schedule.copies = {{original.operation, replica.operation, 1}};
    accept(fixture, schedule, "distinct pure copies each have one owner");

    schedule.copies = {{first, second, 1}};
    expect(verifyScheduleEvents(fixture.graph, schedule), "ownership:", 1,
           {"effectful_or_invalid_copy", "second_write"});
}

void testSemanticBoxes()
{
    Fixture fixture;
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto state = fixture.state("q");
    const auto first = fixture.write("first_write", "q", clock.value, fixture.data);
    const auto second = fixture.write("second_write", "q", clock.value, fixture.data, 1);
    auto schedule = fixture.schedule({writer({first, second}, {clock.operation})}, {{state, {}, {0}, {}}});
    schedule.capacity = 1;
    schedule.partitionMode = PartitionMode::Semantic;
    schedule.units = {first, second};
    schedule.semanticOwners = {0, 0};
    accept(fixture, schedule, "one semantic node fits in a K=1 box");

    auto broken = schedule;
    broken.nodes[0].members = {first};
    broken.nodes.push_back(writer({second}, {clock.operation}));
    broken.compute = {0, 1};
    broken.states[0].writers = {0, 1};
    expect(verifyScheduleEvents(fixture.graph, broken), "two-layer:", 1, {"second_write"});

    schedule.semanticOwners = {0, 1};
    expect(verifyScheduleEvents(fixture.graph, schedule), "two-layer:", 0, {});
    schedule.nodes[0].oversizedSemanticRoots = 2;
    accept(fixture, schedule, "one oversized semantic cluster occupies the whole box");
}

void testPass()
{
    Fixture fixture;
    fixture.graph.setMetadata(simplify::importMetadata, true);
    fixture.graph.setMetadata("grhsim.model", std::string("event-staged"));
    const auto clock = fixture.edge("clock_edge", fixture.input("clk"));
    const auto reset = fixture.edge("reset_edge", fixture.input("reset"));
    const auto state = fixture.state("q");
    const auto first = fixture.write("first_write", "q", clock.value, fixture.data);
    const auto second = fixture.write("second_write", "q", reset.value, fixture.data, 1);
    const auto schedule = fixture.schedule({writer({first, second}, {clock.operation})}, {{state, {}, {}, {}}});
    publishSchedule(fixture.graph, schedule);
    const auto revision = fixture.design.revision();
    PassManager manager;
    std::string error;
    auto pass = transform::makePass("grhsim-partition-verify-events", {}, error);
    if (!pass)
        throw std::runtime_error("Pass factory rejected grhsim-partition-verify-events " + error);
    manager.addPass(std::move(pass));

    PassDiagnostics diagnostics;
    const auto status = manager.run(fixture.design, diagnostics);
    if (status.success || status.changed || fixture.design.revision() != revision)
        throw std::runtime_error("The pass must report failure without changing the design");
    EventVerification report;
    for (const auto& issue : diagnostics.messages())
        report.diagnostics.push_back(issue.message);
    expect(report, "rule 1:", 0, {"second_write"});
    expect(report, "activation:", 0, {"writer-set"});
}

} // namespace

int main()
{
    try {
        testSameEvent();
        testEventAnalysisReuse();
        testFiniteFanout();
        testOrderedSuffixCone();
        testRule2Subset();
        testRule2Top();
        testRule2ExternalSink(ExternalSink::Port);
        testRule2ExternalSink(ExternalSink::OutputCone);
        testRule2ExternalSink(ExternalSink::EventCone);
        testRule2ExternalSink(ExternalSink::DelayedDisplay);
        testRule2Dpi();
        testOrdering();
        testNbaSuffix();
        testOwnership();
        testCopies();
        testSemanticBoxes();
        testPass();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
