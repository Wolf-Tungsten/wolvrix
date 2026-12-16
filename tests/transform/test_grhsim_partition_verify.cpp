#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/partition.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform::partition;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;

void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

struct Fixture {
    Design design;
    Graph& graph;
    OperationId state;
    OperationId reader;
    OperationId inversion;
    OperationId dataLogic;
    OperationId first;
    OperationId second;
    OperationId third;
    OperationId held;
    OperationId task;
    ValueId q;
    ValueId inverted;
    ValueId data;

    explicit Fixture(bool interleaved = false)
        : graph(design.createGraph("top"))
    {
        design.markAsTop("top");
        const auto clk = input("clk");
        const auto reset = input("reset");
        const auto en = input("enable");
        const auto in = input("in");
        const auto clkFire = detector("clock_edge", clk);
        const auto resetFire = detector("reset_edge", reset);

        state = op(grh::op::registerDecl, "state_q");
        grh::setStateLogicalType(graph, state, {ValueType::Logic, 1, false, LogicDomain::TwoState});
        q = value("q");
        reader = op(grh::op::registerReadPort, "read_q", {}, {q});
        graph.setAttr(reader, "regSymbol", std::string("state_q"));
        inverted = value("inverted");
        inversion = op(grh::op::bitNot, "invert_q", {q}, {inverted});
        data = value("data");
        dataLogic = op(grh::op::bitXor, "compute_data", {inverted, in}, {data});

        first = writer("writer_first", 0, clkFire, en, data);
        second = writer("writer_second", interleaved ? 2 : 1, clkFire, en, in);
        third = writer("writer_third", interleaved ? 1 : 2, resetFire, en, in);
        const auto dpiValue = value("dpi_result");
        held = op(sim::op::dpicCall, "held_call", {clkFire, en, in}, {dpiValue});
        graph.setAttr(held, "eventDriven", true);
        graph.bindOutputPort("result", dpiValue);
        task = op(sim::op::systemTask, "task_call", {clkFire, en, in});
        graph.setAttr(task, "eventDriven", true);
        graph.setAttr(task, "name", std::string("strobe"));
    }

    ValueId value(std::string_view name)
    {
        return graph.createValue(graph.internSymbol(name), {ValueType::Logic, 1, false, LogicDomain::TwoState});
    }

    ValueId input(std::string_view name)
    {
        const auto result = value(name);
        graph.bindInputPort(name, result);
        return result;
    }

    OperationId op(OperationKind kind, std::string_view name,
                   std::initializer_list<ValueId> operands = {}, std::initializer_list<ValueId> results = {})
    {
        const auto operation = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto operand : operands) graph.addOperand(operation, operand);
        for (const auto result : results) graph.addResult(operation, result);
        return operation;
    }

    ValueId detector(std::string_view name, ValueId signal)
    {
        const auto result = graph.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::TwoState});
        op(sim::op::edgeDetect, name, {signal}, {result});
        return result;
    }

    OperationId writer(std::string_view name, int order, ValueId fire, ValueId enable, ValueId writeData)
    {
        const auto result = op(sim::op::registerWritePort, name, {fire, enable, writeData});
        graph.setAttr(result, "regSymbol", std::string("state_q"));
        graph.setAttr(result, "writerOrder", int64_t{order});
        return result;
    }

    Schedule baseline(bool activityDrivenOutputs = false)
    {
        Schedule result;
        result.capacity = 1;
        result.cones = classifyCones(graph, 4, activityDrivenOutputs);
        coarsenGraph(graph, result, 4);
        partitionGraph(graph, result, 4);
        duplicateGraph(graph, result, {}, 4);
        orderGraph(graph, result, 4);
        return result;
    }
};

NodeId owner(const Schedule& schedule, OperationId operation)
{
    for (NodeId i = 0; i < schedule.nodes.size(); ++i)
        if (std::ranges::find(schedule.nodes[i].members, operation) != schedule.nodes[i].members.end()) return i;
    throw std::runtime_error("Test operation has no node");
}

void addBeforeOwner(Schedule& schedule, OperationId operation, NodeId destination)
{
    const auto source = owner(schedule, operation);
    auto& members = schedule.nodes[source].members;
    members.erase(std::ranges::find(members, operation));
    schedule.nodes[destination].members.insert(schedule.nodes[destination].members.begin(), operation);
}

void swapCompute(Schedule& schedule, NodeId first, NodeId second)
{
    std::iter_swap(std::ranges::find(schedule.compute, first), std::ranges::find(schedule.compute, second));
}

void expect(const Fixture& f, const Schedule& schedule, std::string_view rule, std::string_view op)
{
    const auto issues = verifySchedule(f.graph, schedule, 4);
    if (std::ranges::any_of(issues, [&](const auto& issue) {
        return issue.starts_with(rule) && issue.find(op) != std::string::npos &&
               (!rule.starts_with("clause ") || issue.find("node ") != std::string::npos);
    })) return;
    for (const auto& issue : issues) std::cerr << issue << '\n';
    throw std::runtime_error("Expected " + std::string(rule) + " at " + std::string(op));
}

void accept(const Fixture& f, const Schedule& schedule)
{
    const auto issues = verifySchedule(f.graph, schedule, 4);
    for (const auto& issue : issues) std::cerr << issue << '\n';
    require(issues.empty(), "Verifier rejected a legal schedule");
}

void checkClauses()
{
    Fixture f;
    const auto baseline = f.baseline();
    accept(f, baseline);
    const auto primary = owner(baseline, f.first);
    const auto alternate = owner(baseline, f.third);
    const auto calculation = owner(baseline, f.dataLogic);
    const auto held = owner(baseline, f.held);
    const auto noResult = owner(baseline, f.task);

    auto schedule = baseline;
    auto& members = schedule.nodes[primary].members;
    members.erase(std::ranges::find(members, f.second));
    schedule.compute.push_back(schedule.nodes.size());
    schedule.nodes.push_back({NodeKind::Write, schedule.nodes[primary].gate, {f.second}});
    expect(f, schedule, "clause 1:", "writer_second");

    schedule = baseline;
    addBeforeOwner(schedule, f.inversion, primary);
    expect(f, schedule, "clause 2:", "invert_q");

    schedule = baseline;
    addBeforeOwner(schedule, f.third, primary);
    expect(f, schedule, "clause 3:", "writer_third");

    schedule = baseline;
    addBeforeOwner(schedule, f.held, primary);
    expect(f, schedule, "clause 4:", "held_call");

    schedule = baseline;
    addBeforeOwner(schedule, f.inversion, held);
    expect(f, schedule, "clause 4:", "invert_q");

    schedule = baseline;
    addBeforeOwner(schedule, f.inversion, noResult);
    expect(f, schedule, "clause 4:", "task_call");

    schedule = baseline;
    swapCompute(schedule, primary, alternate);
    expect(f, schedule, "clause 5:", "writer_third");

    schedule = baseline;
    swapCompute(schedule, owner(baseline, f.inversion), calculation);
    expect(f, schedule, "clause 6:", "compute_data");
    expect(f, schedule, "boundary:", "backward wake");

    schedule = baseline;
    swapCompute(schedule, owner(baseline, f.reader), primary);
    expect(f, schedule, "wake direction:", "read_q");

    schedule = baseline;
    swapCompute(schedule, held, noResult);
    expect(f, schedule, "clause 6:", "task_call");

    schedule = baseline;
    schedule.nodes[calculation].members.push_back(f.inversion);
    expect(f, schedule, "clause 7:", "invert_q");

    schedule = baseline;
    schedule.nodes[calculation].kind = NodeKind::Write;
    expect(f, schedule, "clause 7:", "compute_data");

    f.graph.setAttr(f.second, "writerOrder", int64_t{3});
    expect(f, baseline, "clause 5:", "writer_second");
}

void checkNbaAndPrivateMembers()
{
    Fixture f;
    auto schedule = f.baseline();
    const auto writer = owner(schedule, f.first);
    addBeforeOwner(schedule, f.dataLogic, writer);
    addBeforeOwner(schedule, f.inversion, writer);
    addBeforeOwner(schedule, f.reader, writer);
    std::erase_if(schedule.nodes, [](const Node& node) { return node.members.empty(); });
    orderGraph(f.graph, schedule, 4);
    accept(f, schedule);
    auto& members = schedule.nodes[owner(schedule, f.reader)].members;
    std::rotate(members.begin(), members.begin() + 1, members.end());
    expect(f, schedule, "clause 6:", "read_q");

    Fixture interleaved(true);
    schedule = interleaved.baseline();
    accept(interleaved, schedule);
    require(schedule.states.size() == 1 && schedule.states.front().nba.size() == 3, "Missing interleaved NBA group");
    auto broken = schedule;
    addBeforeOwner(broken, interleaved.dataLogic, owner(broken, interleaved.task));
    expect(interleaved, broken, "NBA:", "writer_first");

    broken = schedule;
    std::ranges::reverse(broken.states.front().nba);
    expect(interleaved, broken, "NBA:", "state_q");

    broken = schedule;
    broken.states.front().readers.clear();
    expect(interleaved, broken, "activation:", "state_q");

    broken = schedule;
    const auto boundary = std::ranges::find(broken.boundaries, interleaved.data, &Boundary::value);
    require(boundary != broken.boundaries.end(), "Missing NBA boundary in fixture");
    boundary->nba = false;
    expect(interleaved, broken, "boundary:", "compute_data");
}

void checkHeldPublication()
{
    Fixture f(true);
    const auto held = f.graph.opResults(f.held).front();
    f.graph.replaceOperand(f.second, 2, held);
    const auto schedule = f.baseline();
    accept(f, schedule);

    const auto publishedValue = f.graph.opOperands(f.second)[2];
    const auto publisher = f.graph.valueDef(publishedValue);
    require(publishedValue != held && publisher && f.graph.opKind(publisher) == grh::op::assign,
            "Held result is missing a distinct combinational NBA publication");
    const auto publishedNode = owner(schedule, publisher);
    require(schedule.nodes[publishedNode].kind == NodeKind::Combinational,
            "NBA publication must belong to a combinational node");

    auto broken = schedule;
    swapCompute(broken, owner(schedule, f.held), publishedNode);
    expect(f, broken, "clause 6:", f.graph.operationDisplayName(publisher));

    f.graph.replaceOperand(f.second, 2, held);
    expect(f, schedule, "NBA:", "writer_second");
    f.graph.replaceOperand(f.second, 2, publishedValue);
    const auto publishedEnable = f.graph.opOperands(f.second)[1];
    const auto enableProducer = f.graph.valueDef(publishedEnable);
    require(enableProducer && f.graph.opKind(enableProducer) == grh::op::assign,
            "Input is missing its NBA publication");
    const auto input = f.graph.opOperands(enableProducer).front();
    f.graph.replaceOperand(f.second, 1, input);
    expect(f, schedule, "NBA:", "writer_second");
}

void checkActivityDrivenOutputs()
{
    Fixture f(true);
    const auto published = f.value("output_value");
    const auto operation = f.op(grh::op::bitNot, "output_logic", {f.q}, {published});
    f.graph.bindOutputPort("driven", published);
    f.graph.bindOutputPort("used_internally", f.inverted);

    auto schedule = f.baseline(true);
    accept(f, schedule);
    require(schedule.cones.output.empty() && schedule.cones.operations.at(operation) == Cone::Compute,
            "output-only logic must participate in Compute");
    const auto row = std::ranges::find(schedule.boundaries, published, &Boundary::value);
    require(row != schedule.boundaries.end() && row->producer == owner(schedule, operation) && row->output,
            "output-only node must publish its result");
    schedule.boundaries.erase(row);
    expect(f, schedule, "boundary:", "output_logic");

    schedule = f.baseline();
    require(!schedule.cones.output.empty(), "legacy schedule must include output logic");
    schedule.cones.activityDrivenOutputs = true;
    expect(f, schedule, "Output:", "activity-driven");
}
} // namespace

int main()
{
    try {
        checkClauses();
        checkNbaAndPrivateMembers();
        checkHeldPublication();
        checkActivityDrivenOutputs();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
