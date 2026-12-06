#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-stage1/stage1.hpp"
#include "transform/grhsim-stage2/stage2.hpp"
#include "transform/pass_factory.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace transform = wolvrix::lib::transform;
namespace stage1 = transform::stage1;
namespace stage2 = transform::stage2;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};

    Fixture()
    {
        design.markAsTop("top");
        graph.setMetadata(stage1::importMetadata, true);
        graph.setMetadata("grhsim.model", std::string("event-staged"));
        graph.setMetadata(stage1::activityMetadata, 1.0);
    }

    ValueId input(std::string_view name)
    {
        const auto value = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, value);
        return value;
    }

    OperationId add(OperationKind kind, std::string_view name, std::initializer_list<ValueId> operands,
                    bool result = true)
    {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        for (auto value : operands)
            graph.addOperand(op, value);
        if (result)
            graph.addResult(op, graph.createTemporaryValue(bit));
        return op;
    }

    ValueId value(OperationId op) const { return graph.opResults(op).front(); }

    void pass(std::string_view name, std::string_view threads = "-threads=4",
              std::string_view capacity = "-capacity=1", std::string_view fixedCost = "-fixed-cost=0")
    {
        std::string error;
        const std::string_view arguments[] = {threads, capacity, fixedCost};
        const auto count = name == "grhsim-stage2-partition" ? 3u : 1u;
        auto pass = transform::makePass(name, std::span(arguments, count), error);
        require(static_cast<bool>(pass), error);
        PassManager manager;
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        if (manager.run(design, diagnostics).success)
            return;
        for (const auto& diag : diagnostics.messages())
            std::cerr << diag.context << ' ' << diag.message << '\n';
        throw std::runtime_error("Pass failed: " + std::string(name));
    }
};

void testCones()
{
    Fixture f;
    auto& g = f.graph;
    const auto in = f.input("in");
    const auto shared = f.add(grh::op::bitNot, "shared", {in});
    const auto edge = f.add(sim::op::edgeDetect, "edge", {f.value(shared)});
    const auto calc = f.add(grh::op::bitXor, "display_arg", {in, f.value(shared)});
    const auto port = f.add(grh::op::bitNot, "make_port", {f.value(shared)});
    g.bindOutputPort("out", f.value(port));
    const auto strobe = f.add(sim::op::systemTask, "strobe", {f.value(edge), f.value(shared), f.value(calc)}, false);
    g.setAttr(strobe, "name", std::string("$strobe"));
    g.setAttr(strobe, "eventDriven", true);
    const auto cones = stage2::classifyCones(g, 4);
    require(cones.event == std::vector<OperationId>{shared, edge}, "wrong Event evaluation order");
    require(cones.output == std::vector<OperationId>{shared, calc, port}, "wrong Output evaluation order");
    require(cones.operations.at(shared) == stage2::Cone::Compute, "shared condition must be in Compute");
    require(cones.operations.at(strobe) == stage2::Cone::Compute, "strobe condition must be in Compute");
    require(cones.operations.at(calc) == stage2::Cone::Output, "display argument must be in Output");
    require(cones.visible == std::vector<ValueId>{f.value(shared)}, "wrong visible values");

    stage2::Schedule schedule;
    schedule.cones = stage2::classifyCones(g, 4, true);
    require(schedule.cones.event == cones.event && schedule.cones.output.empty(),
            "activity-driven outputs must preserve Event and empty Output");
    require(schedule.cones.operations.at(calc) == stage2::Cone::Compute &&
            schedule.cones.operations.at(port) == stage2::Cone::Compute,
            "display arguments and output-only operations must be in Compute");
    require(schedule.cones.visible == std::vector<ValueId>{f.value(shared), f.value(calc), f.value(port)},
            "activity-driven outputs must be visible across phases");
    const auto serial = stage2::classifyCones(g, 1, true);
    require(serial.operations == schedule.cones.operations && serial.visible == schedule.cones.visible,
            "activity-driven cones changed with thread count");
    stage2::publishSchedule(g, schedule);
    const auto reloaded = stage2::readSchedule(g);
    require(reloaded.cones.activityDrivenOutputs && reloaded.cones.output.empty() &&
            reloaded.cones.operations == schedule.cones.operations && reloaded.cones.visible == schedule.cones.visible,
            "activity-driven cones must survive checkpoint reload");
    schedule.cones = cones;
    stage2::publishSchedule(g, schedule);
    require(!stage2::readSchedule(g).cones.activityDrivenOutputs, "legacy cones must clear the mode");
}

void testPartitionModelAndRegistration()
{
    Fixture f;
    auto& g = f.graph;
    const auto in = f.input("in");
    const auto first = f.add(grh::op::bitNot, "first", {in});
    const auto second = f.add(grh::op::bitOr, "second", {f.value(first), f.value(first)});
    stage1::setActivity(g, f.value(first), 0.25);
    for (const auto name : {"grhsim-stage2-cones", "grhsim-stage2-coarsen", "grhsim-stage2-partition",
                            "grhsim-stage2-duplicate", "grhsim-stage2-order", "grhsim-stage2-verify",
                            "grhsim-stage2-model"})
        f.pass(name);
    const auto schedule = stage2::readSchedule(g);
    require(schedule.capacity == 1 && schedule.nodes.size() == 2, "capacity should create two nodes");
    require(schedule.nodes[0].members == std::vector<OperationId>{first} &&
            schedule.nodes[1].members == std::vector<OperationId>{second}, "wrong members");
    require(schedule.compute == std::vector<stage2::NodeId>{0, 1}, "wrong Compute order");
    require(schedule.copies.empty() && schedule.epsilon == 0.0, "unexpected copies");
    const auto model = stage2::evaluateModel(g, schedule, 4);
    require(model.edges == 1 && model.weightedEdges == 0.25 && model.combinational == 2,
            "wrong model count or activity weighting");
    require(model.sizes.size() == 1 && model.sizes.at(1) == 2 && model.nbaStates == 0,
            "wrong members histogram or NBA count");
}

void testFixedPointCapacity()
{
    Fixture f;
    auto& graph = f.graph;
    auto& body = f.design.createGraph("feedback");
    for (int i = 0; i < 3; ++i)
        body.createTemporaryOperation(grh::op::bitNot);
    const auto in = f.input("in");
    const auto before = f.add(grh::op::bitNot, "before", {in});
    const auto fixed = f.add(stage1::fixedPoint, "fixed", {f.value(before)});
    graph.setAttr(fixed, "bodyGraph", body.symbol());
    const auto after = f.add(grh::op::bitNot, "after", {f.value(fixed)});
    stage2::Schedule schedule;
    schedule.capacity = 2;
    schedule.cones = stage2::classifyCones(graph, 4);
    stage2::coarsenGraph(graph, schedule, 4);
    stage2::partitionGraph(graph, schedule, 4);
    require(schedule.nodes.size() == 3 && std::ranges::any_of(schedule.nodes, [&](const auto& node) {
        return node.members == std::vector{fixed};
    }), "oversized fixed point must remain intact");
}

void testWakeSources()
{
    Fixture f;
    const auto a = f.input("a");
    const auto b = f.input("b");
    const auto c = f.input("c");
    const auto d = f.input("d");
    const auto left = f.add(grh::op::bitAnd, "left", {a, b});
    const auto unrelated = f.add(grh::op::bitAnd, "unrelated", {c, d});
    const auto same = f.add(grh::op::bitXor, "same", {b, a, a});
    const auto right = f.add(grh::op::bitOr, "right", {f.value(left), f.value(unrelated), a});
    const auto rightPeer = f.add(grh::op::bitXor, "right_peer", {a, b, c, d});
    const auto sink = f.add(grh::op::bitNot, "sink", {f.value(right)});
    // The two side uses prevent the private-producer rule from masking the
    // cost check while the different-source groups share one boundary value.
    f.add(grh::op::bitOr, "left_side", {f.value(left), f.value(same)});
    f.add(grh::op::bitNot, "unrelated_side", {f.value(unrelated)});
    auto make = [&](std::size_t threads) {
        stage2::Schedule result;
        result.cones = stage2::classifyCones(f.graph, threads);
        stage2::coarsenGraph(f.graph, result, threads);
        stage2::partitionGraph(f.graph, result, threads);
        stage2::orderGraph(f.graph, result, threads);
        stage2::optimizeOrderedGraph(f.graph, result, threads);
        const auto issues = stage2::verifySchedule(f.graph, result, threads);
        require(issues.empty(), issues.empty() ? "" : issues.front());
        return result;
    };
    const auto serial = make(1);
    const auto parallel = make(4);
    require(serial.nodes.size() == parallel.nodes.size(), "wake partition must be deterministic");
    for (std::size_t i = 0; i < serial.nodes.size(); ++i)
        require(serial.nodes[i].members == parallel.nodes[i].members, "wake partition changed with thread count");
    const auto owner = [&](OperationId operation) {
        return std::ranges::find_if(serial.nodes, [&](const auto& node) {
            return std::ranges::find(node.members, operation) != node.members.end();
        });
    };
    require(owner(left) == owner(same), "equal sources must share a node");
    require(owner(right) == owner(rightPeer) && owner(right) == owner(sink), "equal-source dependents must share a node");
    require(owner(left) != owner(right) && owner(unrelated) != owner(right),
            "expensive different-source nodes must stay separate");
}

void testFixedWakeCost()
{
    const auto make = [](bool shared, std::string_view fixedCost, std::string_view threads) {
        Fixture f;
        const auto a = f.input("a");
        const auto b = f.input("b");
        const auto c = f.input("c");
        const auto d = f.input("d");
        const auto e = f.input("e");
        const auto left = f.add(grh::op::bitAnd, "left", {a, b});
        const auto right = f.add(grh::op::bitOr, "right", {shared ? a : d, shared ? b : e, c});
        for (const auto name : {"grhsim-stage2-cones", "grhsim-stage2-coarsen", "grhsim-stage2-partition",
                                "grhsim-stage2-duplicate", "grhsim-stage2-order", "grhsim-stage2-verify"})
            f.pass(name, threads, "-capacity=4", fixedCost);
        const auto schedule = stage2::readSchedule(f.graph);
        std::vector<std::vector<uint32_t>> members;
        for (const auto& node : schedule.nodes) {
            auto& row = members.emplace_back();
            for (const auto operation : node.members) {
                require(operation == left || operation == right, "unexpected fixed-cost schedule member");
                row.push_back(operation == left ? 0 : 1);
            }
        }
        return members;
    };
    require(make(true, "-fixed-cost=0", "-threads=4").size() == 2,
            "zero fixed cost must leave unconnected neighbors separate");
    const auto serial = make(true, "-fixed-cost=8", "-threads=1");
    require(serial == std::vector<std::vector<uint32_t>>{{0, 1}},
            "fixed cost must merge high-overlap small neighbors");
    require(serial == make(true, "-fixed-cost=8", "-threads=4"),
            "fixed-cost schedule changed with thread count");
    require(make(false, "-fixed-cost=64", "-threads=4").size() == 2,
            "sources with low overlap must keep unconnected neighbors separate");
}

void testWriteGroupDependency()
{
    Fixture f;
    auto& graph = f.graph;
    const auto enable = f.input("enable");
    const auto data = f.input("data");
    const auto edge = [&](std::string_view clock, std::string_view name) {
        const auto detector = f.add(sim::op::edgeDetect, name, {f.input(clock)});
        graph.setAttr(detector, "edge", std::string("posedge"));
        graph.setAttr(detector, "prevInit", std::string("1'h0"));
        graph.setAttr(detector, "sampleScope", std::string("event-round"));
        graph.setAttr(detector, "historyUpdate", std::string("unconditional"));
        return f.value(detector);
    };
    const auto fire0 = edge("clock0", "edge0");
    const auto fire1 = edge("clock1", "edge1");
    for (const auto name : {"x", "y"}) {
        const auto decl = f.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(graph, decl, f.bit);
    }
    const auto write = [&](std::string_view name, std::string target, ValueId fire, int64_t order, int64_t group) {
        const auto op = f.add(sim::op::registerWritePort, name, {fire, enable, data}, false);
        graph.setAttr(op, "regSymbol", std::move(target));
        graph.setAttr(op, "writerOrder", order);
        graph.setAttr(op, stage1::writeGroupAttr, group);
    };
    // Contracting both clock groups would require each to execute first.
    write("x_first", "x", fire0, 0, 1);
    write("y_first", "y", fire1, 0, 2);
    write("x_last", "x", fire1, 1, 2);
    write("y_last", "y", fire0, 1, 1);
    for (const auto name : {"grhsim-stage2-cones", "grhsim-stage2-coarsen", "grhsim-stage2-partition",
                            "grhsim-stage2-duplicate", "grhsim-stage2-order", "grhsim-stage2-verify"})
        f.pass(name, "-threads=4", "-capacity=8");
    const auto schedule = stage2::readSchedule(graph);
    const auto model = stage2::evaluateModel(graph, schedule, 4);
    require(model.writes == 3 && model.writeGroups == 1 && model.groupedWrites == 2 &&
            model.singletonGroupWrites == 2 && model.nbaStates == 0,
            "Grouping did not preserve opposite writer orders without deferring state");
}
} // namespace

int main()
{
    try {
        testCones();
        testPartitionModelAndRegistration();
        testFixedPointCapacity();
        testWakeSources();
        testFixedWakeCost();
        testWriteGroupDependency();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
