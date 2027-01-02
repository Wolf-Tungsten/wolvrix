#include "core/detail/firrtl_provenance.hpp"
#include "core/load.hpp"
#include "core/op_definition.hpp"
#include "core/store.hpp"
#include "grhsim_guide_fixture.hpp"
#include "grhsim-test-options.hpp"
#include "../../app/grhsim_sample_activity.hpp"
#include "../../app/grhsim_sample_signature_writer.hpp"
#include "../../lib/transform/grhsim-event-session.hpp"
#include "../../lib/transform/grhsim-partition/shape-decisions.hpp"
#include "../../lib/transform/grhsim-partition/skeleton-decisions.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/local.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-partition/skeleton.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

void testGrhsimEventCompute();
void testGrhsimEventContinuation();

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace transform = wolvrix::lib::transform;
namespace simplify = transform::simplify;
namespace partition = transform::partition;
namespace emit = transform::emit;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

void testNativeInsertion()
{
    using namespace partition::shape_detail;
    const LogicalType scalar{ValueType::Logic, 64, false, LogicDomain::TwoState, {}};
    const LogicalType bits{ValueType::Logic, 64, false, LogicDomain::TwoState, {64}};
    const LogicalType halves{ValueType::Logic, 32, false, LogicDomain::TwoState, {2}};
    const LogicalType fragment{ValueType::Logic, 14, false, LogicDomain::TwoState, {}};
    require(planConcatLeaf(halves, fragment, 11) == ConcatLeaf::NativeInsert &&
            planConcatLeaf(bits, scalar, 0) == ConcatLeaf::NativeInsert &&
            planConcatLeaf(bits, bits, 0) == ConcatLeaf::CopyLeaves,
            "Bounded insertion must retain aligned copies");
    require(partition::inlineProjection(bits, scalar, 0, 64) &&
            partition::inlineProjection(scalar, bits, 0, 64) &&
            !partition::inlineProjection(bits, bits, 0, 64),
            "Only scalar and narrow array projections can exceed sixteen lanes");
}


struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};

    Fixture()
    {
        design.markAsTop("top");
        graph.setMetadata(simplify::importMetadata, true);
        graph.setMetadata("grhsim.model", std::string("event-staged"));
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
        const std::string_view arguments[] = {threads, capacity, fixedCost};
        const auto count = name == "grhsim-partition-merge" ? 3u : 1u;
        runPass(name, std::span(arguments, count));
    }

    void runPass(std::string_view name, std::span<const std::string_view> arguments)
    {
        std::string error;
        auto pass = TestGeneration::makePass(name, arguments, error);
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
    const auto cones = partition::classifyCones(g, 4);
    require(cones.event == std::vector<OperationId>{shared, edge}, "wrong Event evaluation order");
    require(cones.output == std::vector<OperationId>{shared, calc, port}, "wrong Output evaluation order");
    require(cones.operations.at(shared) == partition::Cone::Compute, "shared condition must be in Compute");
    require(cones.operations.at(strobe) == partition::Cone::Compute, "strobe condition must be in Compute");
    require(cones.operations.at(calc) == partition::Cone::Output, "display argument must be in Output");
    require(cones.visible == std::vector<ValueId>{f.value(shared)}, "wrong visible values");

    partition::Schedule schedule;
    schedule.cones = partition::classifyCones(g, 4, true);
    require(schedule.cones.event == cones.event && schedule.cones.output.empty(),
            "activity-driven outputs must preserve Event and empty Output");
    require(schedule.cones.operations.at(calc) == partition::Cone::Compute &&
            schedule.cones.operations.at(port) == partition::Cone::Compute,
            "display arguments and output-only operations must be in Compute");
    require(schedule.cones.visible == std::vector<ValueId>{f.value(shared), f.value(calc), f.value(port)},
            "activity-driven outputs must be visible across phases");
    const auto serial = partition::classifyCones(g, 1, true);
    require(serial.operations == schedule.cones.operations && serial.visible == schedule.cones.visible,
            "activity-driven cones changed with thread count");
    partition::publishSchedule(g, schedule);
    const auto reloaded = partition::readSchedule(g);
    require(reloaded.cones.activityDrivenOutputs && reloaded.cones.output.empty() &&
            reloaded.cones.operations == schedule.cones.operations && reloaded.cones.visible == schedule.cones.visible,
            "activity-driven cones must survive checkpoint reload");
    schedule.cones = cones;
    partition::publishSchedule(g, schedule);
    require(!partition::readSchedule(g).cones.activityDrivenOutputs, "legacy cones must clear the mode");
}

struct EventFixture : Fixture {
    const ValueId enable = input("enable");
    const ValueId data = input("data");
    const OperationId clk = edge("posedge_clk", input("clk"));
    const OperationId rst = edge("posedge_rst", input("rst"));
    int64_t writerOrder = 0;

    EventFixture()
    {
        declareRegister("reg");
    }

    void declareRegister(std::string_view name)
    {
        grh::setStateLogicalType(graph, add(grh::op::registerDecl, name, {}, false), bit);
    }

    OperationId read(std::string_view name, std::string_view state)
    {
        const auto op = add(grh::op::registerReadPort, name, {});
        graph.setAttr(op, "regSymbol", std::string(state));
        return op;
    }

    OperationId edge(std::string_view name, ValueId signal, std::string_view polarity = "posedge")
    {
        const auto detector = add(sim::op::edgeDetect, name, {signal});
        graph.setAttr(detector, "edge", std::string(polarity));
        graph.setAttr(detector, "prevInit", std::string("1'h0"));
        graph.setAttr(detector, "sampleScope", std::string("event-round"));
        graph.setAttr(detector, "historyUpdate", std::string("unconditional"));
        return detector;
    }

    OperationId write(std::string_view name, OperationId fire, OperationId dataOp)
    {
        return write(name, "reg", fire, enable, value(dataOp), writerOrder++);
    }

    OperationId write(std::string_view name, std::string_view state, OperationId fire,
                      ValueId condition, ValueId dataValue, int64_t order = 0)
    {
        const auto op = add(sim::op::registerWritePort, name, {value(fire), condition, dataValue}, false);
        graph.setAttr(op, "regSymbol", std::string(state));
        graph.setAttr(op, "writerOrder", order);
        return op;
    }

    OperationId invert(std::string_view name, ValueId input)
    {
        return add(grh::op::bitNot, name, {input});
    }

    OperationId task(std::string_view name, std::string taskName, OperationId fire, OperationId arg, bool gated)
    {
        const auto op = add(sim::op::systemTask, name, {value(fire), enable, value(arg)}, false);
        graph.setAttr(op, "name", std::move(taskName));
        graph.setAttr(op, "procKind", std::string("always"));
        graph.setAttr(op, "hasTiming", gated);
        graph.setAttr(op, "eventDriven", gated);
        return op;
    }
};

using partition::EventKind;
using partition::TopReason;

const partition::OperationEvents& requireEvents(const EventFixture& f, const partition::EventAnalysis& events,
                                                OperationId op, EventKind selfKind, EventKind userKind,
                                                const partition::Gate& detectors = {})
{
    const auto label = f.graph.operationDisplayName(op);
    const auto* annotation = events.find(op);
    require(annotation != nullptr, label + " has no Compute annotation");
    const auto& self = events.event(annotation->selfEvent);
    const auto& user = events.event(annotation->userEvent);
    require(self.kind == selfKind && (selfKind == EventKind::Gate ? self.detectors == detectors : self.detectors.empty()),
            label + " has the wrong self event");
    require(user.kind == userKind && user.detectors == detectors, label + " has the wrong user event");
    return *annotation;
}

void requireEventReasons(const EventFixture& f, const partition::EventAnalysis& events, OperationId op,
                         std::initializer_list<TopReason> reasons)
{
    const auto& annotation = requireEvents(f, events, op, EventKind::Empty, EventKind::Top);
    for (const auto reason : partition::topReasonKinds) {
        require(annotation.hasTopReason(reason) == (std::ranges::find(reasons, reason) != reasons.end()),
                f.graph.operationDisplayName(op) + " has the wrong Top reasons");
    }
}

void testEventAnnotationGates()
{
    EventFixture f;
    const auto read = f.add(grh::op::registerReadPort, "read", {});
    f.graph.setAttr(read, "regSymbol", std::string("reg"));
    const auto clkOnly = f.invert("clk_only", f.value(read));
    const auto clkWriter = f.write("write_clk", f.clk, clkOnly);
    const auto shared = f.invert("two_clock_users", f.data);
    f.write("write_shared_clk", f.clk, shared);
    const auto rstWriter = f.write("write_shared_rst", f.rst, shared);
    const auto orFire = f.add(grh::op::bitOr, "or_fire", {f.value(f.rst), f.value(f.clk)});
    const auto repeatedFire = f.add(grh::op::bitOr, "repeated_fire", {f.value(orFire), f.value(f.rst)});
    const auto repeatedWriter = f.write("write_repeated", repeatedFire, f.invert("multi_fire_data", f.data));
    const auto dead = f.invert("no_users", f.data);
    const auto earlyWriter = f.write("write_before_data", f.clk, dead);
    const auto lateData = f.invert("data_after_write", f.data);
    f.graph.replaceOperand(earlyWriter, 2, f.value(lateData));
    const auto pure = f.add(sim::op::systemFunction, "pure", {f.data});
    f.graph.setAttr(pure, "name", std::string("onehot"));
    f.graph.setAttr(pure, "effect", std::string("pure"));
    f.write("write_pure_result", f.clk, pure);

    const auto events = partition::analyzeEvents(f.graph, partition::classifyCones(f.graph, 1));
    requireEvents(f, events, read, EventKind::Empty, EventKind::Gate, {f.clk});
    requireEvents(f, events, clkOnly, EventKind::Empty, EventKind::Gate, {f.clk});
    requireEvents(f, events, clkWriter, EventKind::Gate, EventKind::Gate, {f.clk});
    requireEvents(f, events, shared, EventKind::Empty, EventKind::Gate, {f.clk, f.rst});
    requireEvents(f, events, rstWriter, EventKind::Gate, EventKind::Gate, {f.rst});
    requireEvents(f, events, repeatedWriter, EventKind::Gate, EventKind::Gate, {f.clk, f.rst});
    requireEvents(f, events, dead, EventKind::Empty, EventKind::Empty);
    requireEvents(f, events, lateData, EventKind::Empty, EventKind::Gate, {f.clk});
    requireEvents(f, events, pure, EventKind::Empty, EventKind::Gate, {f.clk});
}

void testCanonicalEventAnnotation()
{
    EventFixture f;
    auto& graph = f.graph;
    const auto clock = graph.opOperands(f.clk).front();
    const auto moduleAClock = f.add(grh::op::assign, "copy_a_clock", {clock});
    graph.setValueSymbol(f.value(moduleAClock), graph.internSymbol("module_a$clock"));
    const auto forwarded = f.add(grh::op::assign, "forward_clock", {clock});
    const auto moduleBClock = f.add(grh::op::assign, "copy_b_clock", {f.value(forwarded)});
    graph.setValueSymbol(f.value(moduleBClock), graph.internSymbol("module_b$clock"));
    const auto gatedClock = f.add(grh::op::bitAnd, "gate_clock", {f.value(moduleBClock), f.enable});
    const auto moduleCClock = f.add(grh::op::assign, "copy_c_clock", {f.value(gatedClock)});
    graph.setValueSymbol(f.value(moduleCClock), graph.internSymbol("module_c$clock"));

    const auto posedgeA = f.edge("posedge_a", f.value(moduleAClock));
    const auto posedgeB = f.edge("posedge_b", f.value(moduleBClock));
    const auto gatedEdge = f.edge("posedge_c", f.value(moduleCClock));
    const auto negedgeA = f.edge("negedge_a", f.value(moduleAClock), "negedge");
    const auto either = f.add(grh::op::bitOr, "either_posedge", {f.value(posedgeA), f.value(posedgeB)});
    const auto shared = f.invert("shared_data", f.data);
    const auto writeA = f.write("write_a", posedgeA, shared);
    const auto writeB = f.write("write_b", posedgeB, shared);
    const auto writeEither = f.write("write_either", either, shared);
    const auto writeGated = f.write("write_c", gatedEdge, f.invert("gated_data", f.data));
    const auto writeNegedge = f.write("write_negedge", negedgeA, f.invert("negedge_data", f.data));

    const auto cones = partition::classifyCones(graph, 1);
    const auto raw = partition::analyzeEvents(graph, cones);
    requireEvents(f, raw, writeA, EventKind::Gate, EventKind::Gate, {posedgeA});
    requireEvents(f, raw, writeB, EventKind::Gate, EventKind::Gate, {posedgeB});
    requireEvents(f, raw, writeEither, EventKind::Gate, EventKind::Gate, {posedgeA, posedgeB});
    requireEvents(f, raw, shared, EventKind::Empty, EventKind::Gate, {posedgeA, posedgeB});

    const auto identities = partition::collectDetectorIdentities(graph);
    const auto* edgeA = identities.find(posedgeA);
    const auto* edgeB = identities.find(posedgeB);
    const auto* edgeC = identities.find(gatedEdge);
    require(edgeA && edgeB && edgeA->root == clock && edgeB->root == clock,
            "Both module clocks must trace to the top-level port");
    require(edgeC && edgeC->root == f.value(gatedClock),
            "Clock tracing must stop at the AND gate");
    const auto canonical = partition::analyzeEvents(graph, cones, &identities);
    requireEvents(f, canonical, writeA, EventKind::Gate, EventKind::Gate, {f.clk});
    requireEvents(f, canonical, writeB, EventKind::Gate, EventKind::Gate, {f.clk});
    requireEvents(f, canonical, writeEither, EventKind::Gate, EventKind::Gate, {f.clk});
    requireEvents(f, canonical, shared, EventKind::Empty, EventKind::Gate, {f.clk});
    requireEvents(f, canonical, writeGated, EventKind::Gate, EventKind::Gate, {gatedEdge});
    requireEvents(f, canonical, writeNegedge, EventKind::Gate, EventKind::Gate, {negedgeA});
}

void testEventAnnotationOutsideCompute()
{
    EventFixture f;
    const auto shared = f.invert("shared_ancestor", f.data);
    const auto eventInput = f.invert("event_input", f.value(shared));
    const auto eventUser = f.edge("event_user", f.value(eventInput));
    const auto outputInput = f.invert("output_input", f.value(shared));
    const auto outputUser = f.invert("output_user", f.value(outputInput));
    const auto portInput = f.invert("port_input", f.value(shared));
    f.graph.bindOutputPort("via_output_cone", f.value(outputUser));
    f.graph.bindOutputPort("direct_port", f.value(portInput));
    const auto delayedInput = f.invert("delayed_input", f.value(shared));
    const auto delayedUser = f.invert("delayed_user", f.value(delayedInput));
    const auto delayedTask = f.task("strobe", "$strobe", f.rst, delayedUser, true);
    const auto directDelayed = f.invert("direct_delayed_input", f.value(shared));
    f.task("direct_strobe", "$strobe", f.rst, directDelayed, true);
    f.write("write_event_input", f.clk, eventInput);
    f.write("write_output_input", f.clk, outputInput);
    f.write("write_port_input", f.clk, portInput);
    f.write("write_delayed_input", f.clk, delayedInput);
    f.write("write_direct_delayed_input", f.clk, directDelayed);

    const auto cones = partition::classifyCones(f.graph, 1);
    const auto events = partition::analyzeEvents(f.graph, cones);
    for (const auto op : {eventUser, outputUser, delayedUser})
        require(!events.find(op), "Non-Compute operation has an event annotation");
    requireEventReasons(f, events, eventInput, {TopReason::EventCone});
    requireEventReasons(f, events, outputInput, {TopReason::OutputConeOrPort});
    requireEventReasons(f, events, portInput, {TopReason::OutputConeOrPort});
    requireEventReasons(f, events, delayedInput, {TopReason::DelayedDisplay});
    requireEventReasons(f, events, directDelayed, {TopReason::DelayedDisplay});
    requireEventReasons(f, events, shared, {TopReason::EventCone, TopReason::OutputConeOrPort, TopReason::DelayedDisplay});
    requireEvents(f, events, delayedTask, EventKind::Gate, EventKind::Gate, {f.rst});
    for (const auto op : {shared, eventInput, outputInput, portInput, delayedInput, directDelayed}) {
        const auto& compute = events.event(events.find(op)->computeUserEvent);
        require(compute.kind == EventKind::Gate && compute.detectors == partition::Gate{f.clk},
                "Removing outside users must leave only the Compute writer's clock");
    }
    const auto census = partition::collectEventCensus(f.graph, cones, events);
    require(census.outputOnly == 2 && census.outputOnlyReturningToGate == 2 && census.returnsToGate == 6,
            "Wrong census of operations restored to a detector set");
    require(census.invariantCheckedEdges > 0 && census.invariantViolations == 0,
            "An annotated pure operation does not cover its users' events");
}

void testEventAnnotationEffects()
{
    EventFixture f;
    const auto one = f.add(grh::op::constant, "one", {});
    f.graph.setAttr(one, "constValue", std::string("1'h1"));
    grh::setStateLogicalType(f.graph, f.add(grh::op::latch, "latch", {}, false), f.bit);
    const auto latchArg = f.invert("latch_arg", f.data);
    const auto latch = f.add(sim::op::latchWritePort, "latch_write", {f.enable, f.value(latchArg), f.value(one)}, false);
    f.graph.setAttr(latch, "latchSymbol", std::string("latch"));
    f.graph.setAttr(latch, "writerOrder", int64_t{0});
    const auto taskArg = f.invert("task_arg", f.data);
    const auto ungated = f.task("ungated_task", "$display", one, taskArg, false);
    const auto ungatedDpiArg = f.invert("ungated_dpi_arg", f.data);
    const auto ungatedDpi = f.add(sim::op::dpicCall, "ungated_dpi", {f.value(one), f.enable, f.value(ungatedDpiArg)}, false);
    f.graph.setAttr(ungatedDpi, "eventDriven", false);
    const auto sampleArg = f.invert("sample_arg", f.data);
    const auto sample = f.add(sim::op::systemFunction, "sample", {f.value(sampleArg)});
    const auto externalArg = f.invert("external_arg", f.data);
    const auto external = f.add(sim::op::systemFunction, "external", {f.value(externalArg)});
    f.graph.setAttr(sample, "name", std::string("urandom_range"));
    f.graph.setAttr(sample, "effect", std::string("sample"));
    f.graph.setAttr(external, "name", std::string("fopen"));
    f.graph.setAttr(external, "effect", std::string("external"));
    const auto dpiArg = f.invert("dpi_arg", f.data);
    const auto dpi = f.add(sim::op::dpicCall, "held_dpi", {f.value(f.clk), f.enable, f.value(dpiArg)});
    f.graph.setAttr(dpi, "eventDriven", true);
    const auto heldUser = f.invert("held_result_user", f.value(dpi));
    f.write("write_held_result", f.rst, heldUser);
    f.graph.bindOutputPort("held_result_out", f.value(heldUser));

    const auto events = partition::analyzeEvents(f.graph, partition::classifyCones(f.graph, 1));
    for (const auto op : {latch, ungated, ungatedDpi, sample, external})
        requireEvents(f, events, op, EventKind::Top, EventKind::Top);
    requireEventReasons(f, events, latchArg, {TopReason::LatchWrite});
    requireEventReasons(f, events, taskArg, {TopReason::UngatedCall});
    requireEventReasons(f, events, ungatedDpiArg, {TopReason::UngatedCall});
    requireEventReasons(f, events, sampleArg, {TopReason::SystemFunction});
    requireEventReasons(f, events, externalArg, {TopReason::SystemFunction});
    requireEventReasons(f, events, heldUser, {TopReason::OutputConeOrPort});
    requireEvents(f, events, dpiArg, EventKind::Empty, EventKind::Gate, {f.clk});
    requireEvents(f, events, dpi, EventKind::Gate, EventKind::Gate, {f.clk});
}

void testEventCensusStatsOutput()
{
    EventFixture f;
    const auto combinational = f.invert("combinational", f.data);
    f.write("write_clk", f.clk, combinational);
    const auto outputOnly = f.invert("output_only", f.data);
    f.graph.bindOutputPort("port", f.value(outputOnly));
    constexpr std::string_view conesArgs[]{"-threads=1", "-activity-driven-outputs=1"};
    f.runPass("grhsim-partition-cones", conesArgs);
    require(partition::readSchedule(f.graph).cones.operations.at(outputOnly) == partition::Cone::Compute,
            "The partition fixture must include the output-only operation in Compute");

    StoreJson store;
    const auto before = store.storeToString(f.design);
    require(before.has_value(), "Cannot serialize the graph before the event census");
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = std::filesystem::temp_directory_path() / ("grhsim-event-census-" + std::to_string(nonce) + ".json");
    const auto output = "-event-census-output=" + path.string();
    const std::string_view censusArgs[]{"-threads=1", "-part=partition", "-event-census-only", output};
    f.runPass("grhsim-stats", censusArgs);
    std::ifstream input(path);
    require(input.is_open(), "grhsim-stats did not write the event census");
    std::string contents(std::istreambuf_iterator<char>{input}, {});
    input.close();
    std::filesystem::remove(path);

    require(store.storeToString(f.design) == before, "The event census changed the checkpoint");
    std::erase_if(contents, [](unsigned char character) { return std::isspace(character) != 0; });
    require(contents.find(R"("compute_operations":2,)") != std::string::npos,
            "The event census must exclude output-only operations from Compute");
    require(contents.find(R"("op_self_event":{"empty":1,"gate":1,"top":0})") != std::string::npos,
            "The event census did not serialize the expected self event counts");
    require(contents.find(R"("op_user_event":{"empty":0,"top":0,"distinct_gates":1,)") != std::string::npos &&
            contents.find(R"("detector":"posedge_clk","edge":"posedge","signal":"clk")") != std::string::npos,
            "The event census did not serialize the expected user events and detector names");
    require(contents.find(R"("invariant":{"checked_edges":1,"violations":0})") != std::string::npos,
            "The event census did not report the expected invariant result");

    std::string error;
    constexpr std::string_view missingOutput[]{"-part=partition", "-event-census-only"};
    require(!TestGeneration::makePass("grhsim-stats", missingOutput, error),
            "Event census only requires an output path");
    constexpr std::string_view emptyOutput[]{"-part=partition", "-event-census-output="};
    require(!TestGeneration::makePass("grhsim-stats", emptyOutput, error), "The event census accepted an empty path");
    constexpr std::string_view missingCanonicalOutput[]{"-part=partition", "-event-census-canonical-roots"};
    require(!TestGeneration::makePass("grhsim-stats", missingCanonicalOutput, error),
            "Canonical event census requires an output path");
}

std::string effectCensus(EventFixture& f, std::string_view label)
{
    f.pass("grhsim-partition-cones", "-threads=1");
    StoreJson store;
    const auto before = store.storeToString(f.design);
    require(before.has_value(), "Cannot serialize the graph before the effect census");

    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = std::filesystem::temp_directory_path() /
                      ("grhsim-effect-census-" + std::string(label) + "-" + std::to_string(nonce) + ".json");
    const auto output = "-effect-census-output=" + path.string();
    const std::string_view args[]{"-threads=1", "-part=partition", output};
    f.runPass("grhsim-stats", args);
    std::ifstream input(path);
    require(input.is_open(), "grhsim-stats did not write the effect census");
    std::string contents(std::istreambuf_iterator<char>{input}, {});
    input.close();
    std::filesystem::remove(path);

    require(store.storeToString(f.design) == before, "The effect census changed the checkpoint");
    std::erase_if(contents, [](unsigned char character) { return std::isspace(character) != 0; });
    return contents;
}

bool censusHas(std::string_view census, std::initializer_list<std::string_view> fragments)
{
    return std::ranges::all_of(fragments, [&](std::string_view fragment) {
        return census.find(fragment) != std::string_view::npos;
    });
}

void testEffectCensusCanonicalGuard()
{
    EventFixture f;
    f.declareRegister("b");
    const auto alias = f.add(grh::op::assign, "guard_alias", {f.enable});
    const auto clockAlias = f.add(grh::op::assign, "clock_alias", {f.graph.opOperands(f.clk).front()});
    const auto alternateDetector = f.edge("same_clock", f.value(clockAlias));
    f.write("write_a", "reg", f.clk, f.enable, f.data);
    f.write("write_b", "b", alternateDetector, f.value(alias), f.data);

    const auto census = effectCensus(f, "same-guard");
    require(censusHas(census, {R"("same_guard":{"groups":1,)", R"("write":1,)", R"("acyclic":true)"}),
            "Canonical clock and guard aliases must put both states in one write node");
}

void testEffectCensusConstantGuardAcrossStates()
{
    EventFixture f;
    f.declareRegister("b");
    f.declareRegister("c");
    f.declareRegister("d");
    const auto one = f.add(grh::op::constant, "one", {});
    f.graph.setAttr(one, "constValue", std::string("1'h1"));
    const auto oneAlias = f.add(grh::op::assign, "one_alias", {f.value(one)});
    const auto zero = f.add(grh::op::constant, "zero", {});
    f.graph.setAttr(zero, "constValue", std::string("1'h0"));
    f.write("write_a", "reg", f.clk, f.value(oneAlias), f.data);
    f.write("write_b", "b", f.clk, f.value(one), f.data);
    f.write("write_c", "c", f.clk, f.value(zero), f.data);
    f.write("write_d", "d", f.clk, f.value(zero), f.data);

    const auto census = effectCensus(f, "constant-guard-across-states");
    require(censusHas(census, {R"("same_guard":{"groups":0,)",
                               R"("same_state":{"declared_states":4,"states":4,"ports":4,"groups":4,)",
                               R"("effect_nodes":{"total":4,"write":4,)"}),
            "A constant guard must keep different states in separate effect nodes");
}

void testEffectCensusConstantGuardWithinState()
{
    EventFixture f;
    const auto one = f.add(grh::op::constant, "one", {});
    f.graph.setAttr(one, "constValue", std::string("1'h1"));
    f.write("write_first", "reg", f.clk, f.value(one), f.data, 0);
    f.write("write_second", "reg", f.clk, f.value(one), f.data, 1);

    const auto census = effectCensus(f, "constant-guard-within-state");
    require(censusHas(census, {R"("same_state":{"declared_states":1,"states":1,"ports":2,"groups":1,)",
                               R"("same_guard":{"groups":0,)"}) &&
            census.find(R"("effect_nodes":{"total":1,"write":1,)" ) != std::string::npos,
            "Same-state writes with a constant guard must remain grouped in writer order");
}

void testEffectGuardTuples()
{
    EventFixture f;
    const auto reset = f.input("reset");
    const auto one = f.add(grh::op::constant, "one", {});
    f.graph.setAttr(one, "constValue", std::string("1'h1"));
    const auto alias = f.value(f.add(grh::op::assign, "alias", {f.enable}));
    for (int i = 0; i < 36; ++i) {
        const auto state = "field_" + std::to_string(i);
        f.declareRegister(state);
        const auto enable = i >= 34 ? f.value(one) : (i % 2 ? alias : f.enable);
        f.write("reset_" + state, state, f.clk, i == 33 ? enable : reset, f.data, 1);
        f.write("load_" + state, state, f.clk, i == 33 ? reset : enable, f.data, 0);
    }
    const auto census = effectCensus(f, "guard-tuples");
    require(censusHas(census, {R"("effect_nodes":{"total":5,"write":5,)", R"("acyclic":true)"}),
            "Group 33 matching tuples as 32+1, leaving reversed priority and both free-running fields separate");
}

void testEffectCensusOppositeWriteOrders()
{
    EventFixture f;
    f.declareRegister("b");
    const auto otherGuard = f.input("other_guard");
    f.write("a_first", "reg", f.clk, f.enable, f.data, 0);
    f.write("b_first", "b", f.rst, otherGuard, f.data, 0);
    f.write("a_last", "reg", f.rst, otherGuard, f.data, 1);
    f.write("b_last", "b", f.clk, f.enable, f.data, 1);

    const auto census = effectCensus(f, "opposite-write-orders");
    require(censusHas(census, {R"("rejected":{"count":1,)", R"("write":3,)", R"("acyclic":true)"}),
            "Only one of the two guards can group states with opposite write orders");
}

void testEffectCensusExternalStateCone()
{
    EventFixture f;
    f.declareRegister("b");
    const auto ownsB = f.input("enable_b");
    const auto selfRead = f.read("read_a_for_a", "reg");
    const auto selfData = f.invert("update_a", f.value(selfRead));
    f.write("write_a", f.clk, selfData);
    const auto externalRead = f.read("read_a_for_b", "reg");
    const auto intermediate = f.invert("intermediate_b", f.value(externalRead));
    const auto externalData = f.add(grh::op::bitXor, "update_b", {f.value(intermediate), f.data});
    f.write("write_b", "b", f.clk, ownsB, f.value(externalData));

    const auto census = effectCensus(f, "external-state-cone");
    require(censusHas(census, {R"("absorbed_operations":2,)", R"("retained_cones":1,)",
                               R"("retained_operations":3,)"}),
            "A self-read cone must be absorbed and a cone reading another state must remain intact outside");
}

void testEffectCensusMutualStateReads()
{
    EventFixture f;
    f.declareRegister("b");
    const auto enableB = f.input("enable_b");
    const auto readA = f.read("read_a", "reg");
    const auto readB = f.read("read_b", "b");
    const auto nextA = f.invert("next_a", f.value(readB));
    const auto nextB = f.invert("next_b", f.value(readA));
    f.write("write_a", f.clk, nextA);
    f.write("write_b", "b", f.clk, enableB, f.value(nextB));

    const auto census = effectCensus(f, "mutual-state-reads");
    require(censusHas(census, {R"("acyclic":true)", R"("accepted_expression_nodes":1,)",
                               R"("accepted_effect_nodes":1,)", R"("internalized_values":1,)",
                               R"("cross_node_values":2,)", R"("rejected_rule2":0,)",
                               R"("rejected_rule3_read_before_write":1,)", R"("rejected_rule3_other":0,)"}),
            "A reciprocal read pair must allow one contraction and reject the other via a read-before-write cycle");
}

void testPartitionStatsAndRegistration()
{
    Fixture f;
    auto& g = f.graph;
    const auto in = f.input("in");
    const auto first = f.add(grh::op::bitNot, "first", {in});
    const auto second = f.add(grh::op::bitOr, "second", {f.value(first), f.value(first)});
    for (const auto name : {"grhsim-partition-cones", "grhsim-partition-coarsen", "grhsim-partition-merge",
                            "grhsim-partition-duplicate", "grhsim-partition-order", "grhsim-partition-verify"})
        f.pass(name);
    constexpr std::string_view statsArgs[]{"-threads=4", "-part=partition"};
    f.runPass("grhsim-stats", statsArgs);
    const auto schedule = partition::readSchedule(g);
    require(schedule.capacity == 1 && schedule.nodes.size() == 2, "capacity should create two nodes");
    require(schedule.nodes[0].members == std::vector<OperationId>{first} &&
            schedule.nodes[1].members == std::vector<OperationId>{second}, "wrong members");
    require(schedule.compute == std::vector<partition::NodeId>{0, 1}, "wrong Compute order");
    require(schedule.copies.empty() && schedule.epsilon == 0.0, "unexpected copies");
    const auto stats = partition::collectStats(g, schedule);
    require(stats.edges == 1 && stats.combinational == 2, "wrong edge or node count");
    require(stats.sizes.size() == 1 && stats.sizes.at(1) == 2 && stats.nbaStates == 0,
            "wrong members histogram or NBA count");

    constexpr std::string_view local = "grhsim-partition-local";
    require(std::ranges::count(transform::availableTransformPasses(), local) == 1,
            "local pass registration missing");
    constexpr std::string_view arguments[]{"-top=top", "-threads=2", "-widths=0", "-cse=0",
        "-dead=0", "-selects=0", "-loads=0", "-known-bits=0", "-wide-slices=0", "-aggregates=0",
        "-effect-nodes=0"};
    std::string error;
    auto pass = TestGeneration::makePass(local, arguments, error);
    require(static_cast<bool>(pass), error);
    constexpr std::string_view shape = "grhsim-partition-shape";
    require(std::ranges::count(transform::availableTransformPasses(), shape) == 1,
            "shape pass registration missing");
    constexpr std::string_view shapeArguments[]{"-top=top", "-threads=2", "-max-function-ops=1",
        "-dynamic-counts=0", "-round-continuation=legacy", "-activity-word-registers=0",
        "-elide-perf-counters=0", "-segment-large-supernodes=1"};
    auto shapePass = TestGeneration::makePass(shape, shapeArguments, error);
    require(static_cast<bool>(shapePass), error);
    constexpr std::string_view skeleton = "grhsim-partition-skeleton";
    require(std::ranges::count(transform::availableTransformPasses(), skeleton) == 1,
            "skeleton pass registration missing");
    constexpr std::string_view skeletonArguments[]{"-top=top", "-threads=2", "-max-function-ops=1",
        "-max-tu-functions=1", "-max-eval-rounds=2", "-max-fixed-point-rounds=2", "-dispatch=straight",
        "-dynamic-counts=0", "-activity-word-registers=0", "-elide-perf-counters=0", "-inline-limits=0",
        "-gsim-byte-node-budget=16384", "-gsim-byte-batch-budget=65536"};
    constexpr std::string_view verify = "grhsim-partition-verify-plan";
    require(std::ranges::count(transform::availableTransformPasses(), verify) == 1,
            "plan verification pass registration missing");
    auto verifyPass = TestGeneration::makePass(verify, {}, error);
    require(static_cast<bool>(verifyPass), error);
    for (const auto name : {"grhsim-emit-verify", "grhsim-emit-emit", "grhsim-guide-model",
                            "grhsim-partition-partition", "grhsim-simplify-eliminate",
                            "grhsim-simplify-project-two-state"}) {
        require(!TestGeneration::makePass(name, {}, error) &&
                (error.starts_with("unknown pass: ") || error.starts_with("Unknown stage-one pass: ") ||
                 error.starts_with("Unknown stage-two pass: ")),
                "obsolete name must report an unknown pass: " + std::string(name));
    }
    auto skeletonPass = TestGeneration::makePass(skeleton, skeletonArguments, error);
    require(static_cast<bool>(skeletonPass), error);
    constexpr std::string_view invalidByteBudget[]{"-gsim-byte-node-budget=0"};
    require(!TestGeneration::makePass(skeleton, invalidByteBudget, error),
            "The gsim-byte inline budget must be a positive integer");
    SessionStore session;
    PassManager manager(PassManagerOptions{.session = &session});
    manager.addPass(std::move(pass));
    manager.addPass(std::move(shapePass));
    manager.addPass(std::move(verifyPass));
    manager.addPass(std::move(skeletonPass));
    PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success, "stage-three plan rejected the serialized schedule");
    const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
        &session, transform::event_staged::planSessionKey(g));
    require(plan.skeleton.has_value(), "skeleton pass did not publish a skeleton");
    const auto& model = *plan.skeleton;
    require(!model.functions.empty() && model.functionGroups.size() == model.functions.size(),
            "the skeleton plan must put one function in each translation unit");
    for (std::size_t i = 0; i < model.functionGroups.size(); ++i) {
        const auto& group = model.functionGroups[i];
        require(group.first == i && group.count == 1, "function translation units changed function order");
    }
    require(model.tableGroups.size() == model.tables.size(),
            "the skeleton plan must put one activity table in each translation unit");
    for (std::size_t i = 0; i < model.tableGroups.size(); ++i) {
        const auto& group = model.tableGroups[i];
        require(group.first == i && group.count == 1, "activity table translation units changed table order");
    }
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
    const auto fixed = f.add(simplify::fixedPoint, "fixed", {f.value(before)});
    graph.setAttr(fixed, "bodyGraph", body.symbol());
    const auto after = f.add(grh::op::bitNot, "after", {f.value(fixed)});
    partition::Schedule schedule;
    schedule.capacity = 2;
    schedule.cones = partition::classifyCones(graph, 4);
    partition::coarsenGraph(graph, schedule, 4);
    partition::partitionGraph(graph, schedule, 4);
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
        partition::Schedule result;
        result.cones = partition::classifyCones(f.graph, threads);
        partition::coarsenGraph(f.graph, result, threads);
        partition::partitionGraph(f.graph, result, threads);
        partition::orderGraph(f.graph, result, threads);
        partition::optimizeOrderedGraph(f.graph, result, threads);
        const auto issues = partition::verifySchedule(f.graph, result, threads);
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
        for (const auto name : {"grhsim-partition-cones", "grhsim-partition-coarsen", "grhsim-partition-merge",
                                "grhsim-partition-duplicate", "grhsim-partition-order", "grhsim-partition-verify"})
            f.pass(name, threads, "-capacity=4", fixedCost);
        const auto schedule = partition::readSchedule(f.graph);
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

partition::NodeId ownerOf(const partition::Schedule& schedule, OperationId operation)
{
    for (partition::NodeId node = 0; node < schedule.nodes.size(); ++node)
        if (std::ranges::find(schedule.nodes[node].members, operation) != schedule.nodes[node].members.end())
            return node;
    throw std::runtime_error("Operation has no partition owner");
}

void testTopoMinCut()
{
    // Exercise packing on the same shared input in both topology modes.
    const TestGeneration split{"-gen-partition-split-shared=" + std::string("0")};
    Fixture f;
    auto& graph = f.graph;
    const auto a = f.input("a");
    const auto b = f.input("b");
    const auto c = f.input("c");
    const auto d = f.input("d");
    const auto e = f.input("e");
    const auto tail = f.input("tail");
    const auto edge = f.add(sim::op::edgeDetect, "edge", {f.input("clock")});
    graph.setAttr(edge, "edge", std::string("posedge"));
    graph.setAttr(edge, "prevInit", std::string("1'h0"));
    graph.setAttr(edge, "sampleScope", std::string("event-round"));
    graph.setAttr(edge, "historyUpdate", std::string("unconditional"));

    // Strictly growing wake-source sets keep the combination nodes in this order.
    const auto concatenate = [&](std::string_view name, std::initializer_list<ValueId> bits) {
        const auto operation = f.add(grh::op::concat, name, bits);
        auto type = f.bit;
        type.width = static_cast<int32_t>(bits.size());
        graph.setValueLogicalType(f.value(operation), type);
        return operation;
    };
    const auto first = f.add(grh::op::bitNot, "first", {a});
    const auto producer = f.add(grh::op::bitOr, "producer", {a, b});
    const auto shared = f.value(producer);
    const auto spacer = concatenate("spacer", {a, b, c});
    const auto use1 = concatenate("use1", {shared, shared, c, d});
    const auto use2 = concatenate("use2", {shared, c, d, e});
    const auto last = concatenate("last", {a, b, c, d, e, tail});
    const auto call = f.add(sim::op::systemTask, "call",
                           {f.value(edge), a, f.value(first), f.value(spacer), f.value(use1),
                            f.value(use2), f.value(last)}, false);
    graph.setAttr(call, "name", std::string("$display"));
    graph.setAttr(call, "procKind", std::string("always"));
    graph.setAttr(call, "hasTiming", true);
    graph.setAttr(call, "eventDriven", true);
    const auto after = f.add(grh::op::bitNot, "after", {a});
    const std::vector tailMembers{
        concatenate("after2", {a, b}),
        concatenate("after3", {a, b, c}),
        concatenate("after4", {a, b, c, d}),
        concatenate("after5", {a, b, c, d, e}),
    };
    const auto state = f.add(grh::op::registerDecl, "state", {}, false);
    grh::setStateLogicalType(graph, state, f.bit);
    const auto write = f.add(sim::op::registerWritePort, "write", {f.value(edge), a, b}, false);
    graph.setAttr(write, "regSymbol", std::string("state"));
    graph.setAttr(write, "writerOrder", int64_t{0});
    const auto afterWrite = concatenate("after_write", {a, b, c, d, e, tail});

    const auto run = [&](std::string_view threads, bool enabled) {
        f.pass("grhsim-partition-cones", threads);
        f.pass("grhsim-partition-coarsen", threads);
        const std::string_view options[]{threads, "-capacity=4", "-partition-mode=equal", "-topo-mincut"};
        f.runPass("grhsim-partition-merge", std::span(options).first(enabled ? 4 : 3));
        f.pass("grhsim-partition-order", threads);
        f.pass("grhsim-partition-verify", threads);
        return partition::readSchedule(graph);
    };
    const auto publishesShared = [&](const partition::Schedule& schedule) {
        return std::ranges::any_of(schedule.boundaries, [&](const auto& boundary) {
            return boundary.value == shared && !boundary.consumers.empty();
        });
    };
    const auto baseline = run("-threads=1", false);
    require(baseline.nodes.size() == 14 && publishesShared(baseline),
            "fixture must start with separate nodes and a shared publication");
    const auto serial = run("-threads=1", true);
    const std::vector middle{producer, spacer, use1, use2};
    require(serial.nodes.size() == 8 && !publishesShared(serial) &&
            std::ranges::is_permutation(serial.nodes[ownerOf(serial, producer)].members, middle),
            "mincut must keep all users of the shared value together within capacity");
    require(serial.nodes[ownerOf(serial, call)].members == std::vector{call} &&
            ownerOf(serial, last) != ownerOf(serial, after),
            "mincut must respect the call boundary");
    require(serial.nodes[ownerOf(serial, after)].members == std::vector{after} &&
            std::ranges::is_permutation(serial.nodes[ownerOf(serial, tailMembers.front())].members, tailMembers),
            "equivalent cuts must use the earlier predecessor");
    require(serial.nodes[ownerOf(serial, write)].members == std::vector{write} &&
            serial.nodes[ownerOf(serial, afterWrite)].members == std::vector{afterWrite},
            "mincut must respect the write boundary");
    const auto parallel = run("-threads=4", true);
    require(serial.compute == parallel.compute && serial.nodes.size() == parallel.nodes.size(),
            "mincut compute order changed with thread count");
    for (partition::NodeId i = 0; i < serial.nodes.size(); ++i)
        require(serial.nodes[i].members == parallel.nodes[i].members,
                "mincut membership changed with thread count");
}

void testSplitSharedValues()
{
    const TestGeneration split{"-gen-partition-split-shared=" + std::string("1")};
    Fixture f;
    auto& graph = f.graph;
    const auto a = f.input("a");
    const auto b = f.input("b");
    const auto c = f.input("c");
    const auto d = f.input("d");
    const auto upstream = f.add(grh::op::bitNot, "upstream", {a});
    const auto producer = f.add(grh::op::bitAnd, "producer", {f.value(upstream), b});
    const auto first = f.add(grh::op::bitOr, "first", {f.value(producer), c});
    const auto second = f.add(grh::op::bitXor, "second", {f.value(producer), d});
    const auto run = [&](const char* ratio) {
        const TestGeneration budget{"-gen-partition-split-shared-budget=" + std::string(ratio)};
        for (const auto name : {"grhsim-partition-cones", "grhsim-partition-coarsen", "grhsim-partition-merge",
                                "grhsim-partition-duplicate", "grhsim-partition-order", "grhsim-partition-verify"})
            f.pass(name, "-threads=4", "-capacity=3");
        return partition::readSchedule(graph);
    };

    run("0.25");
    require(graph.operations().size() == 4 && graph.valueUsers(f.value(producer)).size() == 2,
            "One-operation budget must leave the two-operation cone shared");
    const auto schedule = run("0.50");
    const auto replicaValue = graph.opOperands(second).front();
    const auto replica = graph.valueDef(replicaValue);
    require(graph.operations().size() == 6 && replica && replica != producer &&
            graph.opKind(replica) == graph.opKind(producer) && graph.opOperands(replica)[1] == b &&
            graph.opOperands(first).front() == f.value(producer),
            "Two-operation budget must give each reader a separate producer");
    const auto copiedUpstream = graph.valueDef(graph.opOperands(replica).front());
    require(copiedUpstream && copiedUpstream != upstream &&
            graph.opKind(copiedUpstream) == graph.opKind(upstream) && graph.opOperands(copiedUpstream).front() == a,
            "Replica must include the private upstream calculation");
    require(ownerOf(schedule, upstream) == ownerOf(schedule, first) &&
            ownerOf(schedule, producer) == ownerOf(schedule, first) &&
            ownerOf(schedule, copiedUpstream) == ownerOf(schedule, second) &&
            ownerOf(schedule, replica) == ownerOf(schedule, second) &&
            ownerOf(schedule, first) != ownerOf(schedule, second),
            "Private-producer merging must place each cone with its reader");
}

void testInlineCapacity()
{
    Fixture f;
    auto& graph = f.graph;
    const auto input = f.input("in");
    auto makeCopy = [&](ValueId source) {
        const auto operation = graph.createTemporaryOperation(grh::op::assign);
        graph.addOperand(operation, source);
        graph.addResult(operation, graph.createTemporaryValue(f.bit));
        return operation;
    };
    const auto first = makeCopy(input);
    const auto second = makeCopy(f.value(first));
    const auto named = makeCopy(f.value(second));
    const auto namedValue = f.value(named);
    const auto symbol = graph.internSymbol("named");
    graph.setValueSymbol(namedValue, symbol);
    graph.addDeclaredSymbol(symbol);
    const auto reader = f.add(grh::op::bitXor, "reader", {namedValue, f.value(second)});
    graph.bindOutputPort("out", f.value(reader));

    const auto run = [&](bool enabled) {
        partition::Schedule schedule;
        schedule.capacity = 1;
        schedule.partitionMode = partition::PartitionMode::Equal;
        schedule.topoMinCut = true;
        schedule.inlineCapacity = enabled;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1);
        partition::orderGraph(graph, schedule, 1);
        const auto issues = partition::verifySchedule(graph, schedule, 1);
        require(issues.empty(), issues.empty() ? "" : issues.front());
        return schedule;
    };
    const auto baseline = run(false);
    const auto enabled = run(true);
    require(ownerOf(baseline, first) != ownerOf(baseline, second) &&
            ownerOf(enabled, first) == ownerOf(enabled, second),
            "a private same-type copy must be free once it shares its reader's node");
    require(ownerOf(enabled, second) != ownerOf(enabled, named) &&
            ownerOf(enabled, named) != ownerOf(enabled, reader),
            "multi-reader and named copies must retain their capacity weight");
    const auto local = partition::buildLocalPlan(graph, enabled, {}, 1);
    const auto owner = ownerOf(enabled, first);
    const auto& members = enabled.nodes[owner].members;
    const auto position = std::ranges::find(members, first) - members.begin();
    require(local.nodes[owner].members[position].omit,
            "the local plan must omit a private copy exempted from capacity");
}

void testExpressionCapacity()
{
    Fixture f;
    auto& graph = f.graph;
    const auto a = f.input("a");
    const auto b = f.input("b");
    const auto c = f.input("c");
    const auto producer = f.add(grh::op::bitXor, "producer", {a, b});
    const auto reader = f.add(grh::op::bitAnd, "reader", {f.value(producer), c});
    const auto repeated = f.add(grh::op::bitOr, "repeated", {a, c});
    const auto repeatReader = f.add(grh::op::bitXor, "repeat_reader", {f.value(repeated), f.value(repeated)});
    const auto visible = f.add(grh::op::bitAnd, "visible", {a, b});
    const auto visibleReader = f.add(grh::op::bitOr, "visible_reader", {f.value(visible), c});
    graph.bindOutputPort("out", f.value(reader));
    graph.bindOutputPort("out_repeat", f.value(repeatReader));
    graph.bindOutputPort("out_visible", f.value(visible));
    graph.bindOutputPort("out_visible_reader", f.value(visibleReader));

    const auto run = [&](bool enabled) {
        partition::Schedule schedule;
        schedule.capacity = 1;
        schedule.partitionMode = partition::PartitionMode::Equal;
        schedule.topoMinCut = true;
        schedule.expressionCapacity = enabled;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1);
        partition::orderGraph(graph, schedule, 1);
        const auto issues = partition::verifySchedule(graph, schedule, 1);
        require(issues.empty(), issues.empty() ? "" : issues.front());
        return schedule;
    };
    const auto baseline = run(false);
    const auto enabled = run(true);
    require(ownerOf(baseline, producer) != ownerOf(baseline, reader) &&
            ownerOf(enabled, producer) == ownerOf(enabled, reader),
            "A private expression must fit in its reader's full node");
    require(ownerOf(enabled, repeated) != ownerOf(enabled, repeatReader) &&
            ownerOf(enabled, visible) != ownerOf(enabled, visibleReader),
            "Repeated SSA slots and visible values must retain a separate capacity charge");
    require(graph.operations().size() == 6 && enabled.partitionMetrics.expressionCandidates == 1 &&
            enabled.partitionMetrics.expressionCredits == 1,
            "Expression capacity must discount a single operation in an unmodified graph");
}

void testExactWakeSources()
{
    Fixture f;
    std::vector<ValueId> inputs;
    partition::WakeSources legacySources{};
    for (int i = 0; i < 64; ++i) {
        const auto value = f.input("in_" + std::to_string(i));
        inputs.push_back(value);
        partition::addSource(legacySources, value.index, false);
    }
    require(std::ranges::any_of(legacySources, [](uint64_t lane) { return std::popcount(lane) > 20; }),
            "wake-source regression must exceed the legacy equality limit");

    const auto combine = [&](std::string_view name, std::span<const ValueId> operands) {
        const auto op = f.add(grh::op::bitOr, name, {});
        for (const auto operand : operands)
            f.graph.addOperand(op, operand);
        f.graph.bindOutputPort(name, f.value(op));
        return op;
    };
    const auto first = combine("first", inputs);
    const auto half = combine("half", std::span(inputs).first(32));
    std::vector<ValueId> rest(inputs.rbegin(), inputs.rbegin() + 32);
    rest.push_back(f.value(half));
    rest.push_back(inputs.front());
    const auto equivalent = combine("equivalent", rest);
    inputs.back() = f.input("different_input");
    const auto different = combine("different", inputs);

    const auto run = [&](bool exact) {
        constexpr std::string_view cones[] = {"-activity-driven-outputs=1"};
        constexpr std::string_view merge[] = {"-partition-mode=equal", "-exact-wake-sources"};
        f.runPass("grhsim-partition-cones", cones);
        f.pass("grhsim-partition-coarsen");
        f.runPass("grhsim-partition-merge", std::span(merge).first(exact ? 2 : 1));
        f.pass("grhsim-partition-order");
        f.pass("grhsim-partition-verify");
        return partition::readSchedule(f.graph);
    };
    const auto legacy = run(false);
    require(ownerOf(legacy, first) != ownerOf(legacy, equivalent), "legacy source limit must stay in force");
    const auto exact = run(true);
    require(ownerOf(exact, first) == ownerOf(exact, equivalent), "equal broad source sets must share a node");
    require(ownerOf(exact, first) != ownerOf(exact, different), "distinct broad source sets must remain separate");
}

partition::Schedule buildPartition(Fixture& fixture, partition::PartitionMode mode, std::size_t threads,
                                   bool unboundedSameSource = false, bool unboundedWrites = false)
{
    auto& graph = fixture.graph;
    partition::Schedule schedule;
    schedule.unboundedSameSource = unboundedSameSource;
    schedule.unboundedWrites = unboundedWrites;
    schedule.partitionMode = mode;
    schedule.boundaryCost = partition::costPartitionBoundaryCost;
    schedule.fixedCost = partition::costPartitionFixedCost;
    schedule.cones = partition::classifyCones(graph, threads, mode != partition::PartitionMode::EventTwoLayer, {},
                                              mode == partition::PartitionMode::EventTwoLayer);
    partition::coarsenGraph(graph, schedule, threads);
    partition::partitionGraph(graph, schedule, threads);
    partition::orderGraph(graph, schedule, threads);
    partition::optimizeOrderedGraph(graph, schedule, threads);
    const auto errors = partition::verifySchedule(graph, schedule, threads);
    require(errors.empty(), errors.empty() ? "" : errors.front());
    return schedule;
}

void testUnlimitedSameSources()
{
    Fixture fixture;
    auto value = fixture.input("in");
    for (int i = 0; i < 137; ++i)
        value = fixture.value(fixture.add(grh::op::bitNot, "op_" + std::to_string(i), {value}));
    fixture.graph.bindOutputPort("out", value);
    const auto unlimited = buildPartition(fixture, partition::PartitionMode::Equal, 4, true);
    require(unlimited.nodes.size() == 1 && unlimited.nodes.front().members.size() == 137,
            "same-source group must exceed the legacy capacity");
    partition::publishSchedule(fixture.graph, unlimited);
    const auto reloaded = partition::readSchedule(fixture.graph);
    require(reloaded.capacity == 64 && reloaded.nodes.front().members == unlimited.nodes.front().members,
            "unlimited capacity failed the checkpoint round trip");
    const auto limited = buildPartition(fixture, partition::PartitionMode::Equal, 1, false, true);
    require(limited.nodes.size() == 3 && std::ranges::all_of(limited.nodes, [](const auto& node) {
        return node.members.size() <= 64;
    }), "explicit hard capacity must continue splitting same-source groups");
}

void testIndependentWriteCapacity()
{
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto enable = fixture.input("enable");
    const auto data = fixture.input("data");
    const auto edge = fixture.add(sim::op::edgeDetect, "edge", {fixture.input("clock")});
    graph.setAttr(edge, "edge", std::string("posedge"));
    graph.setAttr(edge, "prevInit", std::string("1'h0"));
    graph.setAttr(edge, "sampleScope", std::string("event-round"));
    graph.setAttr(edge, "historyUpdate", std::string("unconditional"));
    for (int i = 0; i < 3; ++i) {
        const auto name = "state_" + std::to_string(i);
        const auto storage = fixture.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(graph, storage, fixture.bit);
        const auto write = fixture.add(sim::op::registerWritePort, name + "_write",
                                       {fixture.value(edge), enable, data}, false);
        graph.setAttr(write, "regSymbol", name);
        graph.setAttr(write, "writerOrder", int64_t{0});
        graph.setAttr(write, simplify::writeGroupAttr, int64_t{1});
    }
    const auto writeNodes = [&](std::string_view option) {
        fixture.pass("grhsim-partition-cones");
        fixture.pass("grhsim-partition-coarsen");
        const std::string_view partitionOptions[] = {"-capacity=2", option};
        fixture.runPass("grhsim-partition-merge", partitionOptions);
        fixture.pass("grhsim-partition-order");
        fixture.pass("grhsim-partition-verify");
        const auto schedule = partition::readSchedule(graph);
        return partition::collectStats(graph, schedule).writes;
    };
    require(writeNodes("-unbounded-same-source") == 2, "same-source option removed the write capacity");
    require(writeNodes("-unbounded-writes") == 1, "unbounded writes did not survive checkpointing");
}

partition::Schedule runSemanticPartition(Fixture& fixture, std::string_view capacity)
{
    constexpr std::string_view cones[]{"-activity-driven-outputs=1"};
    const std::string_view merge[]{"-partition-mode=semantic", capacity};
    fixture.runPass("grhsim-partition-cones", cones);
    fixture.pass("grhsim-partition-coarsen");
    fixture.runPass("grhsim-partition-merge", merge);
    fixture.pass("grhsim-partition-duplicate");
    fixture.pass("grhsim-partition-order");
    fixture.pass("grhsim-partition-verify");
    return partition::readSchedule(fixture.graph);
}

partition::Schedule runEventTwoLayerPartition(Fixture& fixture)
{
    constexpr std::string_view cones[]{"-partition-mode=event-two-layer"};
    constexpr std::string_view merge[]{"-partition-mode=event-two-layer", "-capacity=1"};
    fixture.runPass("grhsim-partition-cones", cones);
    fixture.pass("grhsim-partition-coarsen");
    fixture.runPass("grhsim-partition-merge", merge);
    fixture.pass("grhsim-partition-order");
    fixture.runPass("grhsim-partition-verify-events", {});

    auto schedule = partition::readSchedule(fixture.graph);
    require(schedule.partitionMode == partition::PartitionMode::EventTwoLayer && schedule.capacity == 1 &&
            schedule.compute.size() == schedule.nodes.size() && schedule.copies.empty(),
            "The event-two-layer checkpoint must retain K=1 and schedule each box without duplication");
    require(schedule.semanticOwners.size() == schedule.units.size(),
            "The event-two-layer checkpoint must retain unit ownership");
    for (const auto& node : schedule.nodes) {
        require(!node.members.empty() && node.oversizedSemanticRoots == 0 &&
                node.snEvent && node.snEvent->kind != EventKind::Empty,
                "Each event-two-layer box must have a live event and one unit of capacity");
        const auto roots = std::ranges::count_if(node.members, [&](const auto operation) {
            const auto unit = std::ranges::find(schedule.units, operation);
            require(unit != schedule.units.end(), "A scheduled operation is missing from the unit table");
            const auto index = static_cast<std::size_t>(unit - schedule.units.begin());
            return schedule.semanticOwners.at(index) == index;
        });
        require(roots == 1, "Each K=1 event-two-layer box must contain exactly one semantic root");
    }
    return schedule;
}

void runSchedulePass(Design& design, SessionStore& session, std::string_view name,
                     std::initializer_list<std::string_view> arguments = {},
                     std::string_view expectedError = {})
{
    std::string diagnostic;
    auto pass = TestGeneration::makePass(name, std::span(arguments.begin(), arguments.size()), diagnostic);
    require(static_cast<bool>(pass), "Cannot create " + std::string(name) + ": " + diagnostic);
    PassManager manager(PassManagerOptions{.session = &session});
    manager.addPass(std::move(pass));
    PassDiagnostics diagnostics;
    const bool success = manager.run(design, diagnostics).success;
    for (const auto& entry : diagnostics.messages())
        diagnostic += entry.message + '\n';
    if (expectedError.empty()) {
        require(success, std::string(name) + " failed: " + diagnostic);
    } else {
        require(!success && diagnostic.find(expectedError) != std::string::npos,
                std::string(name) + " expected diagnostic '" + std::string(expectedError) + "', got " + diagnostic);
    }
}

void writeGuideWindows(sample_replay::SampleSignatureWriter& writer, std::span<const std::vector<uint8_t>> phases)
{
    writer.beginWindow(0, 36, 2);
    for (unsigned i = 0; i < 72; ++i)
        writer.observe(phases[i]);
    writer.endWindow();
    writer.beginWindow(200, 4, 2);
    for (unsigned i = 72; i < phases.size(); ++i)
        writer.observe(phases[i]);
    writer.endWindow();
    writer.finish();
}

template<typename Id>
auto writeEventGuideRows(const std::string& prefix, std::span<const Id> keys,
                         std::initializer_list<std::pair<Id, std::vector<unsigned>>> records,
                         std::string keyType, std::string countColumn, bool onlyRecorded = false)
{
    std::vector<std::vector<uint8_t>> phases(80, std::vector<uint8_t>((keys.size() + 7) / 8));
    std::vector<uint8_t> included(keys.size(), !onlyRecorded);
    for (const auto& [id, hits] : records) {
        const auto key = std::ranges::find(keys, id);
        require(key != keys.end(), "Profile record refers to an unknown ID");
        const auto index = key - keys.begin();
        included[index] = 1;
        for (const auto phase : hits)
            phases.at(phase)[index / 8] |= uint8_t{1} << (index % 8);
    }
    sample_replay::SampleSignatureWriter writer(prefix, keys.size(), std::move(keyType),
                                                 std::move(countColumn), included);
    writeGuideWindows(writer, phases);
    return phases;
}

void checkGuidePhases(const Graph& graph, const transform::guide::Model& model, OperationId op,
                      std::initializer_list<unsigned> expected)
{
    std::vector<uint64_t> words(2);
    for (const auto phase : expected)
        words.at(phase / 64) |= uint64_t{1} << (phase % 64);
    const auto record = model.need(op);
    require(record.samples == 80 && std::ranges::equal(record.words, words),
            "Unexpected need phases for " + graph.operationDisplayName(op));
}

void writeOperandNeeds(const std::string& prefix, const Graph& graph, std::span<const std::vector<uint8_t>> changes)
{
    sample_replay::SampleActivityPlan replay(graph);
    std::vector<std::vector<uint8_t>> needs;
    for (const auto& change : changes) {
        const auto bits = replay.need(change);
        needs.emplace_back(bits.begin(), bits.end());
    }
    sample_replay::SampleSignatureWriter writer(prefix + ".need", replay.operationCount(), "o", "needed_phases");
    writeGuideWindows(writer, needs);
}

void testEventGuideWindows()
{
    namespace guide = transform::guide;
    EventFixture f;
    auto& graph = f.graph;
    f.declareRegister("other");
    const auto mixed = f.invert("mixed", graph.opOperands(f.clk).front());
    const auto top = f.invert("event_input", f.data);
    f.edge("observed_edge", f.value(top));
    const auto dead = f.invert("unused", f.data);
    const auto call = f.task("display", "$display", f.clk, mixed, true);
    const auto write = f.write("write", "reg", f.clk, f.enable, f.value(mixed), 0);
    const auto peer = f.write("peer", "reg", f.rst, f.enable, f.value(top), 1);
    const auto other = f.write("other_write", "other", f.rst, f.enable, f.value(mixed));

    const auto directory = std::filesystem::path(WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR) / "guide-windows";
    std::filesystem::create_directories(directory);
    const auto prefix = (directory / "replay").string();
    writeEventGuideRows(prefix, graph.values(), {{f.value(mixed), {2, 5, 65}}},
                        "v", "changed_phases");
    writeEventGuideRows(prefix + ".tru", graph.values(),
                        {{f.value(f.clk), {5, 9, 61, 65, 70, 73, 77}},
                         {f.value(f.rst), {2, 12, 67, 70, 75, 77}},
                         {f.enable, {6, 61, 70, 77}}}, "v", "true_phases", true);
    writeEventGuideRows(prefix + ".need", graph.operations(),
                        {{mixed, {1, 3, 6, 10, 63, 66, 70, 71, 76, 79}},
                         {top, {0, 7, 63, 71, 78}}, {dead, {1, 7, 11}},
                         {call, {6, 71, 79}}, {write, {6}}, {peer, {0}}}, "o", "needed_phases");
    writeEventGuideRows(prefix + ".state", graph.operations(),
                        {{graph.findOperation("reg"), {63, 71, 74, 78}},
                         {graph.findOperation("other"), {11}}}, "o", "changed_phases", true);
    std::ofstream sizes(prefix + ".size.tsv");
    sizes << "kind\twidth\tsize\ngrh.bitNot\t1\t2\ngrhsim.edgeDetect\t1\t6\n"
             "grhsim.registerWritePort\t1\t4\n";
    sizes.close();
    require(sizes.good(), "Cannot write event profile size table");

    const auto partitionWith = [&](SessionStore& session, bool twoLayer) -> const partition::Schedule& {
        const auto mode = twoLayer ? "-partition-mode=event-two-layer" : "-partition-mode=legacy";
        runSchedulePass(f.design, session, "grhsim-partition-cones", {"-in-memory", mode});
        runSchedulePass(f.design, session, "grhsim-partition-coarsen", {"-in-memory"});
        runSchedulePass(f.design, session, "grhsim-partition-merge", {"-in-memory", "-capacity=1"});
        return requireSessionValue<partition::SessionSchedule>(&session, partition::scheduleSessionKey(graph)).schedule;
    };
    SessionStore profiled, predefined, empty;
    guide::GuideModelFixture::publish(profiled, graph, guide::GuideModelFixture::load(graph, prefix));
    const auto& profile = requireSessionValue<guide::Model>(&profiled, guide::modelSessionKey(graph));
    const auto& schedule = partitionWith(profiled, true);
    const auto identities = partition::collectDetectorIdentities(graph);
    const auto events = partition::analyzeEvents(graph, schedule.cones, &identities);
    auto folded = profile;
    guide::foldEventNeeds(folded, graph, events, schedule.units);
    checkGuidePhases(graph, folded, mixed, {2, 5, 9, 12, 65, 67, 70, 77});
    // Event recomputes the inverter. Its Compute copy is used only by
    // the reset writer. Needs at 71 and 78 expire at their window ends.
    checkGuidePhases(graph, folded, top, {2, 12, 67});
    checkGuidePhases(graph, folded, dead, {});
    checkGuidePhases(graph, folded, call, {5, 65});
    checkGuidePhases(graph, folded, write, {5, 65, 77});
    checkGuidePhases(graph, folded, peer, {67, 75});
    checkGuidePhases(graph, folded, other, {2, 12, 67});
    require(guide::count(profile.need(mixed)) == 10 && guide::count(profile.need(dead)) == 3,
            "The session must retain the original profile for other consumers");
    require(std::ranges::equal(profile.tru(f.enable).words, folded.tru(f.enable).words) &&
            std::ranges::equal(profile.chg(f.value(mixed)).words, folded.chg(f.value(mixed)).words),
            "Folding need must preserve sampled truth and value changes");
    const auto boundary = std::ranges::find(schedule.boundaries, f.value(mixed), &partition::Boundary::value);
    require(boundary != schedule.boundaries.end() && !boundary->consumers.empty(),
            "The shared producer must feed a different box");
    uint64_t executedOps = 0;
    for (const auto& node : schedule.nodes) {
        for (unsigned phase = 0; phase < 80; ++phase) {
            if (std::ranges::any_of(node.members, [&](auto op) {
                    return (folded.need(op).words[phase / 64] >> (phase % 64)) & 1;
                }))
                executedOps += node.members.size();
        }
    }
    const auto& metrics = schedule.partitionMetrics.eventGuide;
    require(metrics && metrics->samples == 80 && metrics->rawNeedHits == 23 && metrics->foldedNeedHits == 21 &&
            metrics->boxExecutedOps == executedOps && metrics->crossBoxNotifications == 3 * boundary->consumers.size(),
            "The partition pass must consume the folded profile and measured boundary changes");

    runSchedulePass(f.design, predefined, "grhsim-guide", {"-source=predefined"});
    const auto& synthetic = requireSessionValue<guide::Model>(&predefined, guide::modelSessionKey(graph));
    const auto& presetSchedule = partitionWith(predefined, true);
    auto preset = synthetic;
    guide::foldEventNeeds(preset, graph, events, presetSchedule.units);
    require(guide::count(synthetic.need(mixed)) == 64 &&
            preset.need(mixed).words.front() == UINT64_C(0x5555555555555555) &&
            guide::count(preset.need(dead)) == 0 && presetSchedule.partitionMetrics.eventGuide &&
            presetSchedule.partitionMetrics.eventGuide->samples == 64,
            "Predefined clock and reset hits must fold the same graph into even phases");
    const auto& emptySchedule = partitionWith(empty, true);
    guide::Model virtualCycle;
    guide::foldEventNeeds(virtualCycle, graph, events, emptySchedule.units);
    require(guide::count(virtualCycle.need(dead)) == 1 && !emptySchedule.partitionMetrics.eventGuide &&
            schedule.semanticOwners == presetSchedule.semanticOwners && schedule.semanticOwners == emptySchedule.semanticOwners,
            "The virtual cycle and first-layer ownership must survive event guide selection");
    require(!partitionWith(profiled, false).partitionMetrics.eventGuide && guide::count(profile.need(dead)) == 3,
            "Legacy partition must use the original, unfolded profile");

    // Identical packed offsets can represent different replay times.
    const auto stateWindows = prefix + ".state.signatures.windows.tsv";
    std::ofstream mismatched(stateWindows);
    mismatched << "window_start\tcycles\tstride\tbit_offset\tphase_count\n"
                  "0\t36\t2\t0\t72\n201\t4\t2\t72\t8\n";
    mismatched.close();
    require(mismatched.good(), "Cannot write mismatched state windows");
    SessionStore misaligned;
    guide::GuideModelFixture::publish(misaligned, graph, guide::GuideModelFixture::load(graph, prefix));
    runSchedulePass(f.design, misaligned, "grhsim-partition-cones", {"-in-memory", "-partition-mode=event-two-layer"});
    runSchedulePass(f.design, misaligned, "grhsim-partition-coarsen", {"-in-memory"});
    runSchedulePass(f.design, misaligned, "grhsim-partition-merge", {"-in-memory", "-capacity=1"}, "window");
    std::filesystem::copy_file(prefix + ".need.signatures.windows.tsv", stateWindows,
                               std::filesystem::copy_options::overwrite_existing);
}

void testEventGuideNotifications()
{
    namespace guide = transform::guide;
    EventFixture f;
    auto& graph = f.graph;
    const auto pulse = f.value(f.clk);
    const auto zero = f.add(grh::op::constant, "zero", {});
    graph.setAttr(zero, "constValue", std::string("1'h0"));
    const auto cold = f.value(zero);
    const auto task = [&](std::string_view name, std::string systemName, ValueId guard, ValueId argument) {
        const auto op = f.add(sim::op::systemTask, name, {pulse, guard, argument}, false);
        graph.setAttr(op, "name", std::move(systemName));
        graph.setAttr(op, "procKind", std::string("always"));
        graph.setAttr(op, "hasTiming", true);
        graph.setAttr(op, "eventDriven", true);
        return op;
    };
    const auto fireOnly = task("fire_only", "$display", cold, cold);
    const auto ordinary = task("display", "$display", f.enable, f.data);
    const auto delayed = task("strobe", "$strobe", f.enable, f.data);
    const auto alias = task("fire_as_argument", "$display", cold, pulse);
    const auto dpi = f.add(sim::op::dpicCall, "dpi", {pulse, cold, f.data}, false);
    graph.setAttr(dpi, "eventDriven", true);

    const auto gatedRead = f.read("gated_read", "reg");
    const auto topRead = f.read("top_read", "reg");
    task("use_scalar", "$display", cold, f.value(gatedRead));
    const auto array = f.add(grh::op::registerDecl, "array", {}, false);
    grh::setStateLogicalType(graph, array, LogicalType{ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto address = f.input("address");
    const auto arrayRead = f.add(grh::op::registerReadArrayPort, "array_read", {address});
    graph.setAttr(arrayRead, "regSymbol", std::string("array"));
    task("use_array", "$display", cold, f.value(arrayRead));
    const auto sample = f.add(sim::op::systemFunction, "sample", {f.value(topRead)});
    graph.setAttr(sample, "name", std::string("urandom_range"));
    graph.setAttr(sample, "effect", std::string("sample"));

    const auto directory = std::filesystem::path(WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR) / "guide-notifications";
    std::filesystem::create_directories(directory);
    const auto prefix = (directory / "replay").string();
    const auto changes = writeEventGuideRows(prefix, graph.values(),
        {{pulse, {2, 3, 6, 7, 10, 11, 14, 15, 18, 19, 22, 23, 26, 27, 70, 71, 73, 74, 77, 78}},
         {f.data, {3, 14}}, {f.enable, {8, 10}}, {address, {3, 10, 71, 76}}}, "v", "changed_phases");
    writeEventGuideRows(prefix + ".tru", graph.values(),
                        {{pulse, {2, 6, 10, 14, 18, 22, 26, 70, 73, 77}},
                         {cold, {}}, {f.enable, {8, 9}}}, "v", "true_phases", true);
    writeEventGuideRows(prefix + ".state", graph.operations(),
                        {{graph.findOperation("reg"), {6, 11, 70, 77}}, {array, {14}}},
                        "o", "changed_phases", true);
    // Use replay's operand fanout to produce raw need, including every pulse transition.
    writeOperandNeeds(prefix, graph, changes);
    std::ofstream sizes(prefix + ".size.tsv");
    sizes << "kind\twidth\tsize\ngrhsim.edgeDetect\t1\t6\ngrh.constant\t1\t1\n"
             "grh.registerReadPort\t1\t1\ngrh.registerReadArrayPort\t1\t4\n";
    sizes.close();
    require(sizes.good(), "Cannot write notification profile sizes");

    SessionStore session;
    guide::GuideModelFixture::publish(session, graph, guide::GuideModelFixture::load(graph, prefix));
    const auto& model = requireSessionValue<guide::Model>(&session, guide::modelSessionKey(graph));
    partition::Schedule schedule;
    schedule.cones = partition::classifyCones(graph, 1, false, {}, true);
    partition::coarsenGraph(graph, schedule, 1);
    const auto events = partition::analyzeEvents(graph, schedule.cones);
    auto folded = model;
    guide::foldEventNeeds(folded, graph, events, schedule.units);
    require(guide::count(model.need(fireOnly)) == 20 && guide::count(model.need(gatedRead)) == 0,
            "Raw replay need must include fire transitions and exclude implicit state operands");
    checkGuidePhases(graph, folded, fireOnly, {});
    checkGuidePhases(graph, folded, ordinary, {6, 10, 14});
    checkGuidePhases(graph, folded, delayed, {10});
    checkGuidePhases(graph, folded, dpi, {6, 14});
    checkGuidePhases(graph, folded, alias, {2, 6, 10, 14, 18, 22, 26, 70, 73, 77});
    checkGuidePhases(graph, folded, topRead, {6, 11, 70, 77});
    checkGuidePhases(graph, folded, gatedRead, {10, 14});
    checkGuidePhases(graph, folded, arrayRead, {6, 10, 18, 77});
    require(guide::count(folded.need(sample)) == folded.sampleCount(),
            "An input-sampled system function must wake on every evaluation");
    runSchedulePass(f.design, session, "grhsim-guide", {"-source=predefined"});
    auto synthetic = requireSessionValue<guide::Model>(&session, guide::modelSessionKey(graph));
    guide::foldEventNeeds(synthetic, graph, events, schedule.units);
    require(guide::count(synthetic.need(fireOnly)) == 0 && guide::count(synthetic.need(alias)) == 32 &&
            guide::count(synthetic.need(sample)) == synthetic.sampleCount(),
            "Predefined activity must distinguish the pulse operand, pulse argument and sampled functions");
}

struct EventPackingProfile : EventFixture {
    using Rows = std::initializer_list<std::pair<ValueId, std::vector<unsigned>>>;
    const ValueId secondEnable = input("second_enable");
    const std::vector<unsigned> all{0, 1, 2, 3, 4, 5, 6, 7};

    EventPackingProfile() { declareRegister("second"); }

    transform::guide::Model profile(std::string_view name, Rows changes, Rows truth) {
        const auto directory = std::filesystem::path(WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR) / "packing" / name;
        std::filesystem::create_directories(directory);
        const auto prefix = (directory / "replay").string();
        const auto phases = writeEventGuideRows(prefix, graph.values(), changes, "v", "changed_phases");
        writeOperandNeeds(prefix, graph, phases);
        writeEventGuideRows(prefix + ".tru", graph.values(), truth, "v", "true_phases", true);
        writeEventGuideRows(prefix + ".state", graph.operations(),
                            {{graph.findOperation("reg"), {}}, {graph.findOperation("second"), {}}},
                            "o", "changed_phases", true);
        std::ofstream sizes(prefix + ".size.tsv");
        sizes << "kind\twidth\tsize\ngrhsim.edgeDetect\t1\t6\ngrhsim.registerWritePort\t1\t4\n"
                 "grhsim.registerWriteMaskPort\t1\t10\ngrh.bitAnd\t1\t2\n";
        sizes.close();
        require(sizes.good(), "Cannot write packing profile sizes");
        return transform::guide::GuideModelFixture::load(graph, prefix);
    }

    partition::Schedule pack(const transform::guide::Model& model, std::size_t k, bool contract,
                             std::size_t boundary, std::size_t fixed, bool requireSaving = false,
                             bool exactWakeSources = false) {
        partition::Schedule schedule;
        schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
        schedule.capacity = k;
        schedule.eventContract = contract;
        schedule.requirePublicationSaving = requireSaving;
        schedule.exactWakeSources = exactWakeSources;
        schedule.boundaryCost = boundary;
        schedule.fixedCost = fixed;
        schedule.cones = partition::classifyCones(graph, 1, false, model, true);
        partition::coarsenGraph(graph, schedule, 1, model);
        partition::partitionGraph(graph, schedule, 1, model);
        const auto verification = partition::verifyScheduleEvents(graph, schedule);
        require(verification.diagnostics.empty(),
                verification.diagnostics.empty() ? "" : verification.diagnostics.front());
        return schedule;
    }
};

void testEventContractionLargeFanout()
{
    EventPackingProfile f;
    const auto producer = f.invert("shared", f.data);
    constexpr std::size_t readers = 257;
    for (std::size_t i = 0; i < readers; ++i) {
        const auto suffix = std::to_string(i);
        const auto state = "state_" + suffix;
        f.declareRegister(state);
        f.write("write_" + suffix, state, f.clk, f.input("guard_" + suffix), f.value(producer));
    }
    // Each writer has exactly one incoming edge. None can be reached via
    // another writer, even when the producer has more than 256 outgoing edges.
    const auto schedule = f.pack({}, 1, true, 8, 40);
    const auto& metrics = schedule.partitionMetrics.eventContraction.value();
    require(metrics.semanticNodes == readers + 1 && metrics.mergeIn1.cycleBudget == 0 &&
            metrics.mergeIn1.accepted == readers && schedule.nodes.size() == 1,
            "A large fanout alone must never reject an acyclic contraction");
    const auto priced = f.pack({}, 1, true, 10000, 1, false, true);
    const auto& forward = priced.partitionMetrics.eventContraction->mergeIn1;
    require(forward.cycleBudget == 0 && forward.cost == readers && priced.nodes.size() == readers + 1,
            "Independent guards cannot earn publication savings while other readers remain outside");
}

void testEventContractionPublication()
{
    EventPackingProfile f;
    const auto producer = f.invert("shared", f.data);
    const auto shared = f.value(producer);
    const auto first = f.write("first", "reg", f.clk, f.data, shared);
    const auto second = f.write("second_write", "second", f.clk, f.secondEnable, shared);
    // The first guard is already a source of the producer. The second
    // adds an independent wake of the 4.5-unit producer/guarded writer.
    const auto tie = f.pack({}, 1, true, 3, 1, false, true);
    require(tie.partitionMetrics.eventContraction->mergeIn1.cost == 1 &&
            ownerOf(tie, producer) == ownerOf(tie, first) && ownerOf(tie, first) != ownerOf(tie, second),
            "Insufficient last-reader savings must preserve the boundary");
    const auto saved = f.pack({}, 1, true, 4, 1, false, true);
    require(saved.partitionMetrics.eventContraction->mergeIn1.accepted == 2 && saved.nodes.size() == 1,
            "Only the last reader can pay for the extra wake with a saved publication");
    const auto partial = f.pack({}, 3, false, 3, 1, false, true);
    const auto full = f.pack({}, 3, false, 4, 1, false, true);
    require(partial.nodes.size() == 2 && ownerOf(partial, producer) == ownerOf(partial, first) &&
            full.nodes.size() == 1,
            "B3 must remove an internal wake even while an outside reader keeps the publication live");

    EventPackingProfile phase;
    const auto signal = phase.invert("signal", phase.data);
    const auto detector = phase.edge("signal_edge", phase.value(signal));
    phase.write("clocked", "reg", detector, phase.enable, phase.data);
    grh::setStateLogicalType(phase.graph, phase.add(grh::op::latch, "q", {}, false), phase.bit);
    const auto latch = phase.add(sim::op::latchWritePort, "latch", {phase.secondEnable, phase.value(signal)}, false);
    phase.graph.setAttr(latch, "latchSymbol", std::string("q"));
    phase.graph.setAttr(latch, "writerOrder", int64_t{0});
    const auto pinned = phase.pack({}, 1, true, 10000, 1, false, true);
    require(std::ranges::find(pinned.cones.visible, phase.value(signal)) != pinned.cones.visible.end() &&
            pinned.partitionMetrics.eventContraction->mergeOut1.cost == 1 &&
            ownerOf(pinned, signal) != ownerOf(pinned, latch),
            "An Event reader must keep the publication live after the last Compute use");
}

void testEventGuardedDataCost()
{
    // The variable address is a published input, so the read is not a free
    // local load. A third wake from the enable is affordable only for data.
    for (const bool data : {true, false}) {
        EventPackingProfile f;
        const auto bank = f.add(grh::op::registerDecl, "bank", {}, false);
        grh::setStateLogicalType(f.graph, bank, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
        const auto index = f.value(f.invert("index", f.data));
        const auto load = f.add(grh::op::registerReadArrayPort, "indexed", {index});
        f.graph.setAttr(load, "regSymbol", std::string("bank"));
        f.write("other", "second", f.rst, f.secondEnable, index);
        const auto write = f.write("sink", "reg", f.clk, data ? f.enable : f.value(load),
                                   data ? f.value(load) : f.enable);
        const auto schedule = f.pack({}, 1, true, 1, 1, false, true);
        require((ownerOf(schedule, load) == ownerOf(schedule, write)) == data,
                data ? "Private guarded data did not receive the half-work discount" :
                       "An enable must pay the full wake cost");
        const auto zeroCredit = f.pack({}, 1, true, 0, 0, false, true);
        require((ownerOf(zeroCredit, load) == ownerOf(zeroCredit, write)) == data,
                "Only private guarded data may sink without publication credit");
    }
}

void testEventContractionSharedSources()
{
    EventPackingProfile f;
    const auto shared = f.value(f.add(grh::op::bitAnd, "shared", {f.data, f.input("mask")}));
    f.write("first", "reg", f.clk, f.enable, shared);
    f.write("second_write", "second", f.clk, f.secondEnable, shared);
    // Both inputs of the AND can wake either writer. Only the first
    // writer is affordable. Its private guard cannot wake the second.
    const auto result = f.pack({}, 1, true, 0, 3, false, true);
    const auto& forward = result.partitionMetrics.eventContraction->mergeIn1;
    require(forward.accepted == 1 && forward.cost == 1 && result.nodes.size() == 2,
            "Project a data notification through its producer without inheriting unrelated guards");
}

void testFiniteSiblings()
{
    for (unsigned detectors : {1U, 2U, 3U, 4U}) {
        EventPackingProfile f;
        auto fire = f.rst;
        for (unsigned i = 1; i < detectors; ++i) {
            const auto id = std::to_string(i);
            const auto edge = i == 1 ? f.clk : f.edge("edge" + id, f.input("src" + id));
            fire = f.add(grh::op::bitOr, "or" + id, {f.value(edge), f.value(fire)});
        }
        const auto a = f.invert("a", f.data);
        const auto b = f.invert("b", f.data);
        std::vector<ValueId> guards;
        for (unsigned i = 0; i < 4; ++i) {
            const auto id = std::to_string(i);
            guards.push_back(f.value(f.invert("guard" + id, f.input("en" + id))));
        }
        for (unsigned i = 0; i < 8; ++i) {
            const auto id = std::to_string(i);
            f.declareRegister("q" + id);
            const auto gate = i < 4 ? f.clk : fire;
            f.write("w" + id, "q" + id, gate, guards[i % 4], f.value(i < 4 ? a : b));
        }
        const auto result = f.pack({}, 2, true, 0, 8, false, true);
        const auto& pass = result.partitionMetrics.eventContraction->mergeSiblings;
        const bool shared = detectors == 2 || detectors == 3;
        require((pass.finiteWidening != 0) == shared, "finite siblings require overlap and at most three edges");
        if (shared) require(ownerOf(result, a) == ownerOf(result, b), "unexpected pure sibling ownership");
        if (detectors != 2) continue;

        auto repacked = result;
        repacked.simThreads = 16;
        repacked.cacheGroups = 2;
        partition::partitionGraph(f.graph, repacked, 1);
        require(repacked.mtasks && repacked.partitionMetrics.eventContraction->mergeSiblings.finiteWidening == 0,
                "Parallel planning with one build worker must not inherit serial sibling widening");
        repacked.simThreads = 1;
        repacked.cacheGroups = 1;
        partition::partitionGraph(f.graph, repacked, 16);
        require(!repacked.mtasks && repacked.compute == result.compute &&
                std::ranges::equal(repacked.nodes, result.nodes, [](const auto& left, const auto& right) {
                    return left.members == right.members && left.snEvent == right.snEvent;
                }), "Replanning for serial execution must restore every event box and its member order");
    }
}

void testParallelRegionPacking()
{
    EventPackingProfile fixture;
    for (const auto state : {"left_enable", "right_enable", "left_data", "right_data"})
        fixture.declareRegister(state);
    const auto leftEnable = fixture.read("read_left_enable", "left_enable");
    const auto rightEnable = fixture.read("read_right_enable", "right_enable");
    const auto leftData = fixture.read("read_left_data", "left_data");
    const auto rightData = fixture.read("read_right_data", "right_data");
    const auto left = fixture.write("left", "reg", fixture.clk, fixture.value(leftEnable), fixture.value(leftData));
    const auto right = fixture.write("right", "second", fixture.clk, fixture.value(rightEnable), fixture.value(rightData));

    auto schedule = fixture.pack({}, 3, false, 8, 1);
    require(schedule.nodes.size() == 3 && ownerOf(schedule, leftEnable) != ownerOf(schedule, left),
            "Serial packing must retain the interleaved read order");
    schedule.simThreads = 16;
    schedule.cacheGroups = 2;
    partition::partitionGraph(fixture.graph, schedule, 1);
    require(schedule.nodes.size() == 2 &&
            schedule.nodes[ownerOf(schedule, left)].members == std::vector{leftEnable, leftData, left} &&
            schedule.nodes[ownerOf(schedule, right)].members == std::vector{rightEnable, rightData, right},
            "Parallel regions must bring both inputs to each writer within capacity three");
    schedule.capacity = 6;
    partition::partitionGraph(fixture.graph, schedule, 1);
    require(schedule.nodes.size() == 1, "Parallel regions must not impose hard box boundaries");
}

void testEventSiblings()
{
    EventPackingProfile f;
    const TestGeneration separateRoots{"-gen-partition-max-guard-group-states=" + std::string("1")};
    for (int i = 0; i < 31; ++i) {
        const auto state = "field_" + std::to_string(i);
        f.declareRegister(state);
        f.write("load_" + state, state, f.clk, f.enable, f.data);
    }
    const auto bounded = f.pack({}, 15, true, 8, 8, false, true);
    const auto& pass = bounded.partitionMetrics.eventContraction->mergeSiblings;
    require(pass.accepted == 28 && pass.sameEvent == 28 && bounded.nodes.size() == 3 &&
            std::ranges::all_of(bounded.nodes, [](const auto& n) { return n.members.size() <= 15; }),
            "A shared nonempty wake must fill siblings only to K");
    require(f.pack({}, 1, true, 8, 8, false, true).nodes.size() == 31,
            "K=1 must bypass sibling contraction");

    for (const bool read : {false, true}) {
        EventPackingProfile pair;
        pair.declareRegister("src");
        const auto producer = read ? pair.read("load", "src") : pair.invert("inv", pair.data);
        pair.write("first", "reg", pair.clk, pair.enable, pair.value(producer));
        pair.write("last", "second", pair.clk, pair.enable, pair.value(producer));
        const auto joined = pair.pack({}, 2, true, 64, 1, false, true);
        const auto& metrics = *joined.partitionMetrics.eventContraction;
        require(metrics.mergeSiblings.accepted == 1 && metrics.mergeOut1.accepted == 1 &&
                metrics.supernodes == 1 && joined.nodes.size() == 1,
                "After the readers join, the single-successor producer must contract");
    }

    EventPackingProfile fanin;
    const auto one = fanin.invert("one", fanin.data);
    const auto two = fanin.invert("two", fanin.data);
    const auto consumer = [&](std::string name, std::string target, ValueId en) {
        const auto op = fanin.add(sim::op::registerWriteMaskPort, name,
            {fanin.value(fanin.clk), en, fanin.value(one), fanin.value(two)}, false);
        fanin.graph.setAttr(op, "regSymbol", target);
        fanin.graph.setAttr(op, "writerOrder", int64_t{0});
    };
    consumer("first", "reg", fanin.enable);
    consumer("last", "second", fanin.secondEnable);
    const auto contracted = fanin.pack({}, 2, true, 64, 64, false, true);
    const auto& metrics = *contracted.partitionMetrics.eventContraction;
    require(metrics.mergeSiblings.accepted == 1 && metrics.mergeIn1.accepted == 2 &&
            metrics.supernodes == 1, "Sibling sources must expose both single-predecessor readers");

    EventPackingProfile loads;
    loads.declareRegister("source");
    const auto load = loads.read("load", "source");
    auto condition = loads.enable;
    for (int i = 0; i < 64; ++i) {
        const auto index = std::to_string(i);
        condition = loads.value(loads.add(grh::op::bitAnd, "and_" + index,
                                          {condition, loads.input("in_" + index)}));
    }
    const auto sink = loads.write("sink", "reg", loads.clk, condition, loads.value(load));
    const auto priced = loads.pack({}, 1, true, 8, 1, false, true);
    require(ownerOf(priced, load) == ownerOf(priced, sink),
            "An internal register load should replace the storage load even with many independent wakes");

    EventPackingProfile cycle;
    cycle.write("first", "reg", cycle.clk, cycle.enable, cycle.data, 0);
    cycle.write("middle", "reg", cycle.rst, cycle.secondEnable, cycle.data, 1);
    cycle.write("last", "reg", cycle.clk, cycle.data, cycle.enable, 2);
    const auto safe = cycle.pack({}, 15, true, 8, 8, false, true);
    require(safe.partitionMetrics.eventContraction->mergeSiblings.cycles == 1 && safe.nodes.size() == 3,
            "A sole neighbor on an indirect writer-order path cannot be skipped");

    EventPackingProfile tie;
    tie.declareRegister("third");
    const auto a = tie.write("a", "reg", tie.clk, tie.enable, tie.data);
    const auto b = tie.write("b", "second", tie.clk, tie.secondEnable, tie.data);
    const auto c = tie.write("c", "third", tie.clk, tie.data, tie.enable);
    const auto original = tie.pack({}, 2, false, 8, 8, true, false);
    const auto ranked = tie.pack({}, 2, false, 8, 8, true, true);
    require(ownerOf(original, b) < ownerOf(original, c) && ownerOf(ranked, a) < ownerOf(ranked, c) &&
            ownerOf(ranked, c) < ownerOf(ranked, b), "A ready sibling should win the zero-saving tie");
}

void testEventPackingWakeAndGuard()
{
    EventPackingProfile f;
    const auto rhs = f.input("rhs");
    const auto first = f.write("first", "reg", f.clk, f.enable, f.data);
    const auto second = f.write("second_write", "second", f.clk, f.secondEnable, rhs);
    const auto profile = [&](std::string_view name, std::vector<unsigned> firstNeed,
                             std::vector<unsigned> secondNeed, std::vector<unsigned> enabled) {
        return f.profile(name, {{f.data, firstNeed}, {rhs, secondNeed}},
                         {{f.value(f.clk), f.all}, {f.enable, enabled}, {f.secondEnable, enabled}});
    };
    const auto separate = profile("disjoint", {0, 1, 2}, {3, 4, 5}, f.all);
    const auto common = profile("common", {0, 1, 2}, {0, 1, 2}, f.all);
    const auto active = profile("active-guards", {0, 1, 2}, {2, 3, 4}, f.all);
    const auto inactive = profile("inactive-guards", {0, 1, 2}, {2, 3, 4}, {});
    const auto baseline = f.pack({}, 2, true, 8, 8);
    const auto one = f.pack({}, 1, true, 8, 8);
    require(one.nodes.size() == 2 && baseline.nodes.size() == 1, "Zero-sample packing must keep its structural tie");
    const auto restricted = f.pack({}, 2, true, 8, 8, true);
    const auto structural = f.pack({}, 2, true, 8, 40, false, true);
    require(structural.partitionMetrics.eventPacking->structuralWakeCost && structural.nodes.size() == 2 &&
            structural.semanticOwners == baseline.semanticOwners,
            "The shared fire operand cannot wake two independent writers");
    const auto& savings = restricted.partitionMetrics.eventPacking->savings.value();
    require(restricted.nodes.size() == 2 && restricted.semanticOwners == baseline.semanticOwners &&
            savings.rejectedIntervals == 1 && savings.unrestricted.boxes == baseline.nodes.size() &&
            savings.unrestricted.zeroSavingBoxes == 1 && savings.selected.zeroSavingBoxes == 0 &&
            savings.selected.multiClusterBoxes == 0,
            "Independent writers share no publication even when reducing box entries would be cheaper");
    for (const auto& [model, boxes] : {std::pair{separate, 2u}, {common, 1u}, {active, 2u}, {inactive, 1u}}) {
        const auto k1 = f.pack(model, 1, true, 8, 8);
        const auto k2 = f.pack(model, 2, true, 8, 8, true, true);
        require(!k2.partitionMetrics.eventPacking->structuralWakeCost, "Samples take precedence over static wakes");
        require(!k2.partitionMetrics.eventPacking->savings, "Sampled packing must use its original objective");
        require(k1.nodes.size() == one.nodes.size() && ownerOf(k1, first) == ownerOf(one, first) &&
                ownerOf(k1, second) == ownerOf(one, second) && k1.compute == one.compute,
                "A guide must preserve K=1 cluster membership and B2 order");
        require(k2.units == baseline.units && k2.semanticOwners == baseline.semanticOwners &&
                k2.partitionMetrics.eventContraction->supernodes == one.nodes.size() &&
                k2.partitionMetrics.eventPacking->clusters == one.nodes.size(),
                "Sampled B3 cuts must preserve first-layer ownership and fixed B1 clusters");
        require(k2.nodes.size() == boxes, "B3 must price common entries, exclusive wakes and guarded bodies");
        require(ownerOf(k2, first) <= ownerOf(k2, second), "B3 cuts must preserve B2 cluster order");
    }
}

void testCoEnabledRegisterWakes()
{
    const auto packed = [](bool alias, bool differentClock, bool differentEnable, bool multiple) {
        EventPackingProfile f;
        f.declareRegister("out_a");
        f.declareRegister("out_b");
        const auto a = f.read("read_a", "reg");
        const auto b = f.read("read_b", "second");
        auto enable = differentEnable ? f.secondEnable : f.enable;
        if (alias) enable = f.value(f.add(grh::op::assign, "forward_enable", {enable}));
        f.write("load_a", "reg", f.clk, f.enable, f.data);
        f.write("load_b", "second", differentClock ? f.rst : f.clk, enable, f.input("other"));
        if (multiple) f.write("override_b", "second", f.clk, f.secondEnable, f.data, 1);
        const auto x = f.write("save_a", "out_a", f.clk, f.value(a), f.data);
        const auto y = f.write("save_b", "out_b", f.clk, f.value(b), f.data);
        const auto plan = f.pack({}, 4, true, 8, 1, false, true);
        return ownerOf(plan, x) == ownerOf(plan, y);
    };
    require(packed(false, false, false, false) && packed(true, false, false, false),
            "Co-enabled readers must share the structural wake across identity copies");
    require(!packed(false, true, false, false) && !packed(false, false, true, false) &&
            !packed(false, false, false, true), "Unrelated register wakes must remain independent");
}

void testEventPackingStructuralOverlap()
{
    EventPackingProfile f;
    f.write("first", "reg", f.clk, f.enable, f.data);
    f.write("second_write", "second", f.clk, f.secondEnable, f.data);
    // The common data source saves one entry. Each independent enable adds
    // one test and half of the other writer's three-unit body.
    require(f.pack({}, 2, false, 8, 4, false, true).nodes.size() == 2 &&
            f.pack({}, 2, false, 8, 6, false, true).nodes.size() == 1,
            "Partial overlap must trade a common entry for the two companion bodies");
    require(f.pack({}, 2, false, 8, 40, true, true).nodes.size() == 2,
            "An explicit publication constraint still applies to the structural cost");
    EventPackingProfile same;
    same.write("first", "reg", same.clk, same.enable, same.data);
    same.write("second_write", "second", same.clk, same.data, same.enable);
    const auto packed = same.pack({}, 2, false, 8, 1, false, true);
    require(packed.partitionMetrics.eventPacking->clusters == 2 && packed.nodes.size() == 1,
            "Equal source sets in different operand order must have no companion cost");
}

void testEventPackingCrossDomain()
{
    EventPackingProfile f;
    f.declareRegister("third");
    const auto shared = f.invert("shared", f.data);
    const auto narrower = f.invert("narrower", f.value(shared));
    const auto first = f.write("first", "reg", f.clk, f.enable, f.value(narrower));
    f.write("second_write", "second", f.clk, f.secondEnable, f.value(narrower));
    const auto other = f.write("other", "third", f.rst, f.enable, f.value(shared));
    const auto one = f.pack({}, 1, false, 0, 100, false, true);
    const auto mixed = f.pack({}, 2, false, 0, 100, false, true);
    require(mixed.semanticOwners == one.semanticOwners && mixed.partitionMetrics.eventPacking->mixedBoxes == 1 &&
            ownerOf(mixed, shared) == ownerOf(mixed, narrower) && ownerOf(mixed, first) != ownerOf(mixed, other),
            "A pure reader may widen to its producer's domain without changing either fixed writer");
    const auto& domain = mixed.nodes[ownerOf(mixed, shared)].snEvent;
    require(domain && domain->detectors.size() == 2, "The packed box must carry the full union of detector identities");

    EventPackingProfile fixed;
    const auto a = fixed.write("first", "reg", fixed.clk, fixed.enable, fixed.data);
    const auto b = fixed.write("second_write", "second", fixed.rst, fixed.enable, fixed.data);
    const auto split = fixed.pack({}, 2, false, 100, 1000, false, true);
    require(ownerOf(split, a) != ownerOf(split, b), "Shared data cannot combine distinct fixed effects");
}

void testEventPackingMask()
{
    EventPackingProfile f;
    const auto mask = f.input("mask");
    const auto rhs = f.input("rhs");
    const auto masked = f.add(sim::op::registerWriteMaskPort, "masked",
                              {f.value(f.clk), f.enable, f.data, mask}, false);
    f.graph.setAttr(masked, "regSymbol", std::string("reg"));
    f.graph.setAttr(masked, "writerOrder", int64_t{0});
    f.write("other", "second", f.clk, f.secondEnable, rhs);
    const auto profile = [&](std::string_view name, std::vector<unsigned> enabled, std::vector<unsigned> nonzero) {
        return f.profile(name, {{f.data, {0, 1, 2}}, {rhs, {2, 3, 4}}},
                         {{f.value(f.clk), f.all}, {f.enable, enabled}, {mask, nonzero}, {f.secondEnable, {}}});
    };
    const auto disabled = profile("mask-disabled", {}, f.all);
    const auto zero = profile("mask-zero", f.all, {});
    const auto nonzero = profile("mask-nonzero", f.all, f.all);
    // Across two extra wakes for each writer, their enable tests cost 4. Testing
    // the enabled mask adds 4, and executing the masked body adds a further 14.
    require(f.pack(disabled, 2, true, 0, 5).nodes.size() == 1 && f.pack(zero, 2, true, 0, 5).nodes.size() == 2,
            "An enabled masked writer must pay for testing a zero mask");
    require(f.pack(zero, 2, true, 0, 12).nodes.size() == 1 && f.pack(nonzero, 2, true, 0, 12).nodes.size() == 2,
            "An enabled masked writer must charge its body only when its mask is nonzero");
}

void testEventPackingPublication()
{
    EventPackingProfile f;
    const auto producer = f.add(grh::op::bitAnd, "shared", {f.data, f.input("mask")});
    const auto shared = f.value(producer);
    const auto first = f.write("first", "reg", f.clk, f.enable, shared);
    const auto second = f.write("second_write", "second", f.clk, f.secondEnable, shared);
    const std::vector<unsigned> readerNeed{0, 1, 2};
    const auto profile = [&](std::string_view name, std::vector<unsigned> changes) {
        return f.profile(name, {{f.data, f.all}, {shared, changes},
                                {f.enable, readerNeed}, {f.secondEnable, readerNeed}},
                         {{f.value(f.clk), f.all}, {f.enable, f.all}, {f.secondEnable, f.all}});
    };
    const auto stable = profile("stable-publication", {});
    const auto frequent = profile("frequent-publication", readerNeed);
    const auto baseline = f.pack({}, 1, false, 20, 0);
    require(baseline.nodes.size() == 3, "A shared producer and two independent effects need three semantic nodes");
    const auto partial = f.pack({}, 2, false, 20, 8, true);
    const auto allReaders = f.pack({}, 3, false, 20, 8, true);
    const auto& savings = allReaders.partitionMetrics.eventPacking->savings.value();
    require(partial.nodes.size() == 3 && allReaders.nodes.size() == 1 &&
            allReaders.semanticOwners == baseline.semanticOwners && savings.clusterPublications == 1 &&
            savings.selected.internalizedValues == 1 && savings.rejectedIntervals == 2,
            "Reject both partial intervals but continue to the full interval that contains both readers");
    // Including both readers saves one changed value at three phases. The two 4-op
    // write bodies otherwise accompany five extra wakes each, costing 40 units.
    const auto checkSplit = [&](const partition::Schedule& schedule) {
        require(schedule.nodes.size() == 2 && ownerOf(schedule, producer) != ownerOf(schedule, first) &&
                ownerOf(schedule, first) == ownerOf(schedule, second),
                "A publication must be charged once until its last reader is internal");
        require(schedule.semanticOwners == baseline.semanticOwners, "Splitting changed the semantic roots");
    };
    checkSplit(f.pack(stable, 3, false, 20, 0));
    checkSplit(f.pack(frequent, 3, false, 10, 0));
    checkSplit(f.pack(frequent, 2, false, 20, 0));
    const auto internal = f.pack(frequent, 3, false, 20, 0);
    require(internal.nodes.size() == 1 && internal.semanticOwners == baseline.semanticOwners,
            "Saving a frequent publication to all readers must outweigh companion work");
}

void testEmitBudgets()
{
    const auto check = [](std::string_view pass, std::initializer_list<std::string_view> args,
                          std::string_view invalid = {}) {
        std::string error;
        const auto built = transform::makePass(pass, args, error);
        require(invalid.empty() ? built && error.empty() : !built && error.find(invalid) != error.npos,
                "Wrong emitter budget precedence in " + std::string(pass) + " " + error);
    };
    constexpr auto shape = "grhsim-partition-shape";
    constexpr auto skeleton = "grhsim-partition-skeleton";
    check(shape, {});
    check(skeleton, {});
    for (auto pass : {shape, skeleton}) {
        check(pass, {"-max-function-ops=0"}, "-max-function-ops");
        check(pass, {"-max-function-ops=32"});
    }
    check(skeleton, {"-gsim-byte-node-budget=1x"}, "-gsim-byte-node-budget");
    check(skeleton, {"-gsim-byte-batch-budget=-1"}, "-gsim-byte-batch-budget");
    check(skeleton, {"-gsim-byte-node-budget=128", "-gsim-byte-batch-budget=65536"});
    check(shape, {"-gen-waveform=1"});
    check(shape, {"-gen-waveform=1", "-gen-waveform=0"}, "Duplicate");
    check(shape, {"-gen-waveform=invalid"}, "Invalid");
    check(shape, {"-gen-mtask-inter-ratio=0"}, "Invalid");
    check(shape, {"-gen-mtask-inter-ratio=64"});
    check(shape, {"-gen-mtask-inter-ratio=65"}, "Invalid");
    check(shape, {"-gen-hot-min-direct-prob=nan"}, "Invalid");
    check(shape, {"-gen-p8-shannon-min-cost=3"}, "Invalid");
    check(shape, {"-gen-unknown=1"}, "Unknown");
    check(shape, {"-gen-commit-placement=invalid"}, "Invalid");
}

void testInheritedPartitionCosts()
{
    const auto check = [](partition::PartitionMode mode, std::size_t boundaryCost, std::size_t fixedCost,
                          bool explicitCost = false) {
        Fixture fixture;
        fixture.add(grh::op::bitNot, "compute", {fixture.input("input")});
        SessionStore session;
        if (mode == partition::PartitionMode::Semantic) {
            runSchedulePass(fixture.design, session, "grhsim-partition-cones",
                            {"-in-memory", "-partition-mode=semantic"});
        } else {
            runSchedulePass(fixture.design, session, "grhsim-partition-cones", {"-in-memory"});
        }
        runSchedulePass(fixture.design, session, "grhsim-partition-coarsen", {"-in-memory"});
        if (explicitCost)
            runSchedulePass(fixture.design, session, "grhsim-partition-merge", {"-in-memory", "-fixed-cost=17"});
        else
            runSchedulePass(fixture.design, session, "grhsim-partition-merge", {"-in-memory"});
        const auto& schedule = requireSessionValue<partition::SessionSchedule>(
            &session, partition::scheduleSessionKey(fixture.graph)).schedule;
        require(schedule.partitionMode == mode && schedule.boundaryCost == boundaryCost &&
                schedule.fixedCost == fixedCost,
                "Merge without a mode must select costs for the inherited partition mode");
    };
    check(partition::PartitionMode::Legacy, partition::defaultBoundaryCost, partition::defaultFixedCost);
    check(partition::PartitionMode::Legacy, partition::defaultBoundaryCost, 17, true);
    check(partition::PartitionMode::Semantic, partition::costPartitionBoundaryCost,
          partition::costPartitionFixedCost);
    const auto event = [](std::initializer_list<std::string_view> options, std::size_t expected) {
        Fixture fixture;
        fixture.add(grh::op::bitNot, "compute", {fixture.input("input")});
        SessionStore session;
        runSchedulePass(fixture.design, session, "grhsim-partition-cones",
                        {"-in-memory", "-partition-mode=event-two-layer", "-capacity=64"});
        runSchedulePass(fixture.design, session, "grhsim-partition-coarsen", {"-in-memory"});
        runSchedulePass(fixture.design, session, "grhsim-partition-merge", options);
        const auto& schedule = requireSessionValue<partition::SessionSchedule>(
            &session, partition::scheduleSessionKey(fixture.graph)).schedule;
        require(schedule.fixedCost == expected, "Incorrect event dispatch entry cost");
    };
    event({"-in-memory", "-exact-wake-sources", "-same-activity"}, partition::serialEventFixedCost);
    event({"-in-memory", "-exact-wake-sources", "-same-activity", "-sim-threads=4"},
          partition::parallelEventFixedCost);
    event({"-in-memory", "-exact-wake-sources"}, partition::costPartitionFixedCost);
    event({"-in-memory", "-exact-wake-sources", "-same-activity", "-fixed-cost=0"}, 0);
}

void buildScheduleForPlan(Design& design, SessionStore& session, partition::PartitionMode mode,
                          const std::filesystem::path& checkpoint = {})
{
    const bool event = mode == partition::PartitionMode::EventTwoLayer;
    const auto modeArg = event ? "-partition-mode=event-two-layer" : "-partition-mode=semantic";
    auto& graph = *design.findGraph("top");
    runSchedulePass(design, session, "grhsim-partition-cones", {"-in-memory", modeArg});
    const auto key = partition::scheduleSessionKey(graph);
    const auto& cones = requireSessionValue<partition::SessionSchedule>(&session, key);
    require(cones.schedule.partitionMode == mode && (!event || cones.schedule.capacity == 1),
            "The Cones pass must record the mode before merge and use event K=1");
    runSchedulePass(design, session, "grhsim-partition-coarsen", {"-in-memory"});
    runSchedulePass(design, session, "grhsim-partition-merge", {"-in-memory", modeArg, "-capacity=1"});
    if (!event)
        runSchedulePass(design, session, "grhsim-partition-duplicate", {"-in-memory"});
    runSchedulePass(design, session, "grhsim-partition-order", {"-in-memory"});
    const auto verify = event ? "grhsim-partition-verify-events" : "grhsim-partition-verify";
    if (checkpoint.empty()) {
        runSchedulePass(design, session, verify, {"-in-memory"});
        require(!graph.metadata(partition::checkpointMetadata), "The in-memory route published a checkpoint");
    } else {
        const auto checkpointArg = "-checkpoint=" + checkpoint.string();
        runSchedulePass(design, session, verify, {"-in-memory", checkpointArg});
    }
    const auto& verified = requireSessionValue<partition::SessionSchedule>(&session, key);
    require(verified.verified && verified.matches(graph), "Stage two must stamp the verified in-memory schedule");
}

const partition::Schedule& prepareVerifiedSchedule(Design& design, SessionStore& session,
                                                    bool dynamicCounts = false)
{
    runSchedulePass(design, session, "grhsim-partition-local");
    runSchedulePass(design, session, "grhsim-partition-shape",
                    {dynamicCounts ? "-dynamic-counts=1" : "-dynamic-counts=0"});
    runSchedulePass(design, session, "grhsim-partition-verify-plan");
    const auto& graph = *design.findGraph("top");
    const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
        &session, transform::event_staged::planSessionKey(graph));
    require(plan.verified && plan.matches(graph), "Stage three must publish a verified plan");
    require(plan.local.has_value() && plan.shape.has_value(),
            "Every schedule must enter local and Shape planning");
    return plan.schedule;
}

std::string readEmittedText(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    std::string contents(std::istreambuf_iterator<char>{input}, {});
    require(!contents.empty(), "Expected a nonempty model artifact " + path.string());
    return contents;
}

void emitVerifiedEventPlan(Design& design, SessionStore& session, const std::filesystem::path& output,
                           bool dynamicCounts = false)
{
    const auto statsPath = output / "emit-stats.json";
    const auto model = output / "model";
    const auto statsArg = "-model-output=" + statsPath.string();
    const auto modelArg = "-output=" + model.string();
    const auto countsArg = dynamicCounts ? "-dynamic-counts=1" : "-dynamic-counts=0";
    runSchedulePass(design, session, "grhsim-stats", {"-part=emit", statsArg});
    runSchedulePass(design, session, "grhsim-partition-skeleton", {countsArg});
    runSchedulePass(design, session, "grhsim-emit", {modelArg, countsArg});
    require(readEmittedText(statsPath).find("\"node_operations\"") != std::string::npos,
            "Emit statistics must record the event box sizes");
    const auto stats = readEmittedText(statsPath);
    require(stats.find("\"version\": \"grhsim-emit-stats-v2\"") != std::string::npos &&
            stats.find("\"local_rewrites_by_event\"") != std::string::npos &&
            stats.find("\"local_rewrites_by_kind\"") == std::string::npos &&
            stats.find("\"again_state_candidates\"") != std::string::npos &&
            stats.find("\"segmentation\"") != std::string::npos &&
            stats.find("\"largest_segment_statement_bytes\": ") != std::string::npos,
            "Event emission must write v2 event statistics and omit legacy kind groups");
    const auto manifest = readEmittedText(model / "manifest.json");
    require(manifest.find("\"grhsim-emit-model-v1\"") != std::string::npos &&
            manifest.find("\"partition_mode\": \"event-two-layer\"") != std::string::npos,
            "Event emission must produce a model manifest");
    readEmittedText(model / "Makefile");
    if (dynamicCounts) {
        const auto metadata = readEmittedText(model / "dynamic-count-nodes.tsv");
        require(std::ranges::count(metadata, '\n') > 1, "Dynamic count emission must write node metadata rows");
        require(metadata.starts_with("node\tevent\toperations\top_kinds\texamples\toperation_ordinals\n") &&
                metadata.find("\ttop\t") != std::string::npos && metadata.find("\tgate\t") != std::string::npos,
                "Event dynamic metadata must expose top/gate without legacy node-kind projection");
    }
}

void requireSamePlan(const Graph& graph, const partition::Schedule& memory,
                     const Graph& reloaded, const partition::Schedule& disk)
{
    const auto convertReference = [](const auto& from, const auto& to, auto reference) {
        const auto pos = std::ranges::find(from, reference);
        require(pos != from.end() && pos - from.begin() < std::ssize(to),
                "Invalid graph reference in the in-memory plan");
        return to[pos - from.begin()];
    };
    const auto convertOperation = [&](OperationId op) {
        return convertReference(graph.operations(), reloaded.operations(), op);
    };
    const auto convertValue = [&](ValueId value) {
        return convertReference(graph.values(), reloaded.values(), value);
    };
    const auto sameOperations = [&](const auto& a, const auto& b) {
        return std::ranges::equal(a, b, {}, convertOperation);
    };

    require(memory.capacity == disk.capacity && memory.partitionMode == disk.partitionMode &&
            memory.compute == disk.compute, "Checkpoint changed plan mode, capacity or Compute order");
    require(sameOperations(memory.units, disk.units) && memory.semanticOwners == disk.semanticOwners,
            "Checkpoint changed semantic ownership or its unit references");
    require(memory.nodes.size() == disk.nodes.size(), "Checkpoint changed node count");
    for (std::size_t i = 0; i < memory.nodes.size(); ++i) {
        const auto& a = memory.nodes[i];
        const auto& b = disk.nodes[i];
        require(sameOperations(a.members, b.members), "Checkpoint changed node members or their order");
        if (memory.partitionMode == partition::PartitionMode::EventTwoLayer) {
            require(a.snEvent && b.snEvent && a.snEvent->kind == b.snEvent->kind &&
                    sameOperations(a.snEvent->detectors, b.snEvent->detectors),
                    "Checkpoint changed the node event or its ordered detector list");
        } else {
            require(!a.snEvent && !b.snEvent && a.kind == b.kind && sameOperations(a.gate, b.gate),
                    "Checkpoint changed the legacy node kind or gate");
        }
    }
    require(!memory.boundaries.empty() && memory.boundaries.size() == disk.boundaries.size(),
            "Checkpoint changed boundary count");
    for (std::size_t i = 0; i < memory.boundaries.size(); ++i) {
        const auto& a = memory.boundaries[i];
        const auto& b = disk.boundaries[i];
        require(convertValue(a.value) == b.value && a.producer == b.producer && a.consumers == b.consumers &&
                a.event == b.event && a.output == b.output && a.nba == b.nba,
                "Checkpoint changed a boundary reference, consumers or flags");
    }
    require(memory.states.size() == disk.states.size(), "Checkpoint changed state count");
    for (std::size_t i = 0; i < memory.states.size(); ++i) {
        const auto& a = memory.states[i];
        const auto& b = disk.states[i];
        require(convertOperation(a.declaration) == b.declaration && a.readers == b.readers &&
                a.writers == b.writers && sameOperations(a.nba, b.nba),
                "Checkpoint changed a state declaration, readers, writers or NBA order");
    }
}

void requireSameEventLocalPlan(const Graph& memoryGraph, const SessionStore& memorySession,
                               const Graph& diskGraph, const SessionStore& diskSession)
{
    require(std::ranges::equal(memoryGraph.operations(), diskGraph.operations()) &&
            std::ranges::equal(memoryGraph.values(), diskGraph.values()),
            "Fixture reload changed IDs used for direct local-plan equality");
    const auto& memoryLocal = requireSessionValue<transform::event_staged::SessionPlan>(
        &memorySession, transform::event_staged::planSessionKey(memoryGraph)).local.value();
    const auto& diskLocal = requireSessionValue<transform::event_staged::SessionPlan>(
        &diskSession, transform::event_staged::planSessionKey(diskGraph)).local.value();
    require(memoryLocal.stats == diskLocal.stats && memoryLocal.byKind == diskLocal.byKind &&
            memoryLocal.byEvent == diskLocal.byEvent &&
            memoryLocal.nodes == diskLocal.nodes &&
            std::ranges::equal(memoryLocal.nodes, diskLocal.nodes, {},
                               &partition::LocalNode::provenanceAliases,
                               &partition::LocalNode::provenanceAliases),
            "Memory and disk routes produced different event local plans");
}

void requireSameShape(const emit::Shape& memory, const emit::Shape& disk)
{
    const auto sameStatements = [](const auto& left, const auto& right) {
        return std::ranges::equal(left, right, [](const emit::Statement& a, const emit::Statement& b) {
            return a.code == b.code && a.operation == b.operation && a.servedValue == b.servedValue &&
                a.additionalOperations == b.additionalOperations && a.provenanceOperations == b.provenanceOperations &&
                std::ranges::equal(a.valueSites, b.valueSites, [](const auto& x, const auto& y) {
                    return x.line == y.line && x.value == y.value;
                });
        });
    };
    require(memory.publicMembers == disk.publicMembers && memory.members == disk.members &&
            memory.declarations == disk.declarations && memory.boundaryValues == disk.boundaryValues &&
            memory.boundarySlots == disk.boundarySlots && memory.outputValueSlots == disk.outputValueSlots,
            "Checkpoint changed the declarations or boundary slots");
    require(memory.outputBlockEnds == disk.outputBlockEnds && memory.eventBlockEnds == disk.eventBlockEnds &&
            memory.initializeBytes == disk.initializeBytes &&
            sameStatements(memory.initialize, disk.initialize) && sameStatements(memory.dumpState, disk.dumpState) &&
            sameStatements(memory.input, disk.input) && sameStatements(memory.event, disk.event) &&
            sameStatements(memory.output, disk.output) && sameStatements(memory.afterOutput, disk.afterOutput),
            "Checkpoint changed input, Event or Output statements");
    require(memory.nodeGates == disk.nodeGates && memory.nodePrologues == disk.nodePrologues &&
            memory.nodeEpilogues == disk.nodeEpilogues &&
            memory.nodeUsesActivityTables == disk.nodeUsesActivityTables &&
            std::ranges::equal(memory.nodes, disk.nodes, sameStatements) &&
            std::ranges::equal(memory.nba, disk.nba, sameStatements),
            "Checkpoint changed Compute or NBA statements");
    const auto& a = memory.activity;
    const auto& b = disk.activity;
    const auto publicationCounts = [](const auto& p) {
        return std::array{p.forwardSites, p.backwardSites, p.forwardTargets, p.backwardTargets,
                          p.eventResampleSites, p.backwardStateSites, p.reactivateSites,
                          p.againStateCandidates, p.againStateSites, p.againBoundaryCandidates, p.againBoundarySites};
    };
    require(a.slots == b.slots && a.topWordMask == b.topWordMask && a.eventInputs == b.eventInputs &&
            a.stickyEnable == b.stickyEnable && a.leafReaders == b.leafReaders && a.stateTableEntries == b.stateTableEntries &&
            a.eventTwoLayer == b.eventTwoLayer && publicationCounts(a.publications) == publicationCounts(b.publications) &&
            a.preciseRoundContinuation == b.preciseRoundContinuation &&
            a.observableEventPulses == b.observableEventPulses && a.dynamicCounts == b.dynamicCounts &&
            a.activityWordRegisters == b.activityWordRegisters && a.perfCounters == b.perfCounters &&
            std::ranges::equal(a.values, b.values, [](const auto& x, const auto& y) {
                return x.words == y.words && x.fallback == y.fallback && x.readsProducer == y.readsProducer &&
                       x.eventResample == y.eventResample;
            }) && std::ranges::equal(a.states, b.states, [](const auto& x, const auto& y) {
                return x.begin == y.begin && x.count == y.count && x.tableBegin == y.tableBegin &&
                       x.eventResample == y.eventResample;
            }) && std::ranges::equal(a.stateWords, b.stateWords, [](const auto& x, const auto& y) {
                return x.word == y.word && x.readers == y.readers && x.writers == y.writers;
            }) && std::ranges::equal(a.valueFallbacks, b.valueFallbacks, [](const auto& x, const auto& y) {
                return x.words == y.words && x.backward == y.backward;
            }) && std::ranges::equal(a.nodePublications, b.nodePublications, [](const auto& x, const auto& y) {
                return x.words == y.words && x.valueRows == y.valueRows && x.stateRows == y.stateRows &&
                       x.reactivateSites == y.reactivateSites;
            }), "Checkpoint changed the word masks or activity table rows");
}

void testSchedulePlanRoundTrip()
{
    EventFixture f;
    f.declareRegister("b");
    f.write("write_a", "reg", f.clk, f.enable, f.data);
    const auto read = f.read("read_a", "reg");
    f.edge("observe_a", f.value(read));
    // The event sampler has its own copy of read_a. Supply a real Top
    // effect as well as the two-edge writer for the checkpoint round trip.
    const auto one = f.add(grh::op::constant, "always", {});
    f.graph.setAttr(one, "constValue", std::string("1'h1"));
    f.task("report", "$display", one, f.invert("argument", f.data), false);
    const auto update = f.invert("update_b", f.value(read));
    const auto privateData = f.add(grh::op::bitXor, "private_data_b", {f.value(update), f.data});
    const auto fire = f.add(grh::op::bitOr, "clk_or_rst", {f.value(f.clk), f.value(f.rst)});
    f.write("write_b", "b", fire, f.enable, f.value(privateData));
    f.graph.setValueSymbol(f.value(update), f.graph.internSymbol("tap"));
    f.graph.bindOutputPort("tap", f.value(update));
    SessionStore lateModeSession;
    runSchedulePass(f.design, lateModeSession, "grhsim-partition-cones", {"-in-memory"});
    runSchedulePass(f.design, lateModeSession, "grhsim-partition-coarsen", {"-in-memory"});
    runSchedulePass(f.design, lateModeSession, "grhsim-partition-merge", {"-in-memory", "-partition-mode=event-two-layer"});
    runSchedulePass(f.design, lateModeSession, "grhsim-partition-order", {"-in-memory"});
    runSchedulePass(f.design, lateModeSession, "grhsim-partition-verify-events", {"-in-memory"});
    const auto& lateMode = requireSessionValue<partition::SessionSchedule>(
        &lateModeSession, partition::scheduleSessionKey(f.graph)).schedule;
    require(lateMode.cones.outputPhaseLocal && lateMode.cones.outputPublications.empty(),
            "Choosing the event mode at Merge must use the event Output contract");
    auto invalidPublication = lateMode;
    const auto boundary = std::ranges::find(invalidPublication.boundaries, f.value(read), &partition::Boundary::value);
    require(boundary != invalidPublication.boundaries.end() && boundary->event && !boundary->output,
            "The shared read must publish to Event only");
    boundary->output = true;
    const auto verification = partition::verifyScheduleEvents(f.graph, invalidPublication);
    require(std::ranges::any_of(verification.diagnostics, [](const auto& issue) {
        return issue.find("invalid_output_publication") != std::string::npos;
    }), "An Event boundary cannot claim to publish a recomputed Output value");

    const auto stageOne = StoreJson().storeToString(f.design);
    require(stageOne.has_value(), "Cannot store stage-one test input");
    const std::filesystem::path artifacts(WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR);
    std::filesystem::create_directories(artifacts);
    for (const auto mode : {partition::PartitionMode::Semantic, partition::PartitionMode::EventTwoLayer}) {
        const bool event = mode == partition::PartitionMode::EventTwoLayer;
        const auto path = artifacts / (event
            ? "schedule-v2-event-two-layer.json" : "schedule-v2-semantic.json");
        auto memory = LoadJson().load(*stageOne);
        SessionStore memorySession;
        buildScheduleForPlan(memory, memorySession, mode);
        const auto& memoryPlan = prepareVerifiedSchedule(memory, memorySession, event);
        require(!memoryPlan.nodes.empty() && !memoryPlan.semanticOwners.empty(),
                "Round-trip fixture must exercise the mode's real node and ownership lists");
        if (event) {
            require(std::ranges::any_of(memoryPlan.nodes, [](const auto& node) {
                return node.snEvent && node.snEvent->kind == EventKind::Top;
            }), "Round-trip fixture must exercise Top event rows");
            require(std::ranges::any_of(memoryPlan.nodes, [](const auto& node) {
                return node.snEvent && node.snEvent->kind == EventKind::Gate && node.snEvent->detectors.size() == 2;
            }), "Round-trip fixture must exercise an ordered list of multiple detectors");
        }

        auto serialized = LoadJson().load(*stageOne);
        SessionStore checkpointSession;
        buildScheduleForPlan(serialized, checkpointSession, mode, path);
        auto reloaded = LoadJson().loadFile(path);
        SessionStore diskSession;
        const auto& diskPlan = prepareVerifiedSchedule(reloaded, diskSession, event);
        const auto& memoryGraph = *memory.findGraph("top");
        const auto& diskGraph = *reloaded.findGraph("top");
        requireSamePlan(memoryGraph, memoryPlan, diskGraph, diskPlan);
        if (event) {
            require(std::ranges::any_of(memoryPlan.nodes, [&](const auto& node) {
                return std::ranges::any_of(node.members, [&](auto op) {
                    return partition::isWrite(memoryGraph.opKind(op));
                }) && std::ranges::any_of(node.members, [&](auto op) {
                    return memoryGraph.opKind(op) == grh::op::bitXor;
                });
            }), "The round trip must exercise a mixed box with a local producer and write");
            requireSameEventLocalPlan(memoryGraph, memorySession, diskGraph, diskSession);
            const auto memoryOutput = artifacts / "emit-event-memory";
            const auto diskOutput = artifacts / "emit-event-disk";
            emitVerifiedEventPlan(memory, memorySession, memoryOutput, true);
            emitVerifiedEventPlan(reloaded, diskSession, diskOutput, true);
            for (const auto artifact : {"emit-stats.json", "model/manifest.json", "model/Makefile",
                                        "model/dynamic-count-nodes.tsv"}) {
                require(readEmittedText(memoryOutput / artifact) == readEmittedText(diskOutput / artifact),
                        "Memory and disk routes changed emitted artifact " + std::string(artifact));
            }
        }
    }
}

void testScheduleCheckpointRefusals()
{
    using Rows = std::vector<int64_t>;
    EventFixture f;
    const auto alias = f.edge("clock_alias", f.graph.opOperands(f.clk).front());
    f.write("write_a", "reg", alias, f.enable, f.data);
    const auto schedule = runEventTwoLayerPartition(f);
    require(schedule.nodes.size() == 1 && schedule.nodes.front().snEvent ==
            partition::Event{EventKind::Gate, {f.clk}}, "Refusal fixture must have one canonical gated row");
    require(!f.graph.metadata("grhsim.partition.sn-events"), "v2 must not store a node event sidecar");
    const auto original = std::get<Rows>(*f.graph.metadata(partition::checkpointMetadata));

    constexpr std::size_t version = 0;
    constexpr std::size_t capacity = 1;
    constexpr std::size_t mode = 2;
    constexpr int64_t emptyEvent = 3;
    constexpr int64_t gateEvent = 4;
    require(original.at(version) == 2 && original.at(capacity) == 1 &&
            original.at(mode) == static_cast<int64_t>(partition::PartitionMode::EventTwoLayer),
            "Missing v2 mode and capacity header");
    std::size_t units = mode + 1;
    for (int list = 0; list < 4; ++list)
        units += 1 + static_cast<std::size_t>(original.at(units));
    const auto nodeCount = units + 1 + 2 * static_cast<std::size_t>(original.at(units));
    const auto rowKind = nodeCount + 2;
    const auto detector = rowKind + 2;
    const auto aliasReference = 1 + std::ranges::distance(f.graph.operations().begin(),
                                                          std::ranges::find(f.graph.operations(), alias));
    require(original.at(nodeCount) == 1 && original.at(rowKind) == gateEvent && original.at(rowKind + 1) == 1 &&
            aliasReference != original.at(detector), "Unexpected v2 event row in refusal fixture");

    const auto reject = [&](std::size_t index, int64_t replacement, std::string_view keyword) {
        auto rows = original;
        rows.at(index) = replacement;
        f.graph.setMetadata(partition::checkpointMetadata, std::move(rows));
        try {
            partition::readSchedule(f.graph);
        } catch (const std::invalid_argument& error) {
            std::string diagnostic = error.what();
            std::ranges::transform(diagnostic, diagnostic.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            require(diagnostic.find(keyword) != std::string::npos,
                    "Expected checkpoint diagnostic '" + std::string(keyword) + "', got " + diagnostic);
            return;
        }
        throw std::runtime_error("Accepted invalid checkpoint expecting diagnostic '" + std::string(keyword) + "'");
    };
    reject(version, 1, "v1");
    reject(mode, static_cast<int64_t>(partition::PartitionMode::Semantic), "node row shape");
    reject(rowKind, static_cast<int64_t>(partition::NodeKind::Write), "node row shape");
    reject(rowKind, 99, "event kind");
    reject(rowKind, emptyEvent, "∅");
    reject(detector, aliasReference, "canonical detector");
    reject(nodeCount, 0, "node count");
    reject(nodeCount, 2, "node count");
    reject(capacity, 0, "positive capacity");
    auto larger = original;
    larger.at(capacity) = 2;
    f.graph.setMetadata(partition::checkpointMetadata, std::move(larger));
    require(partition::readSchedule(f.graph).capacity == 2,
            "Expected a positive capacity greater than one in a v2 checkpoint");
}

void testEventMixedPlanEmits()
{
    const std::filesystem::path artifacts(WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR);
    EventFixture writeOnly;
    writeOnly.write("write_only", "reg", writeOnly.clk, writeOnly.enable, writeOnly.data);
    SessionStore writeOnlySession;
    buildScheduleForPlan(writeOnly.design, writeOnlySession, partition::PartitionMode::EventTwoLayer);
    prepareVerifiedSchedule(writeOnly.design, writeOnlySession);
    emitVerifiedEventPlan(writeOnly.design, writeOnlySession, artifacts / "emit-event-write-only");

    EventFixture f;
    const auto read = f.read("read_a", "reg");
    const auto update = f.invert("update_a", f.value(read));
    const auto write = f.write("write_a", f.clk, update);
    SessionStore session;
    buildScheduleForPlan(f.design, session, partition::PartitionMode::EventTwoLayer);
    const auto& plan = prepareVerifiedSchedule(f.design, session);
    const auto box = ownerOf(plan, write);
    require(plan.nodes.at(box).members == std::vector{read, update, write},
            "Emission fixture must have both combinational and write members in execution order");
    const auto& localPlan = requireSessionValue<transform::event_staged::SessionPlan>(
        &session, transform::event_staged::planSessionKey(f.graph)).local.value();
    require(localPlan.nodes.at(box).members.size() == plan.nodes.at(box).members.size() &&
            !localPlan.nodes.at(box).members[0].omit && !localPlan.nodes.at(box).members[1].omit &&
            !localPlan.nodes.at(box).members[2].omit &&
            partition::verifyLocalPlan(f.graph, plan, localPlan, 1).empty(),
            "The mixed node must retain its state read, write data and write in replay verification");
    auto corruptEventTotals = localPlan;
    ++corruptEventTotals.byEvent[1].members;
    const auto eventTotalIssues = partition::verifyLocalPlan(f.graph, plan, corruptEventTotals, 1);
    require(std::ranges::find(eventTotalIssues, "Stage-three local rewrite count does not match its node plans") !=
                eventTotalIssues.end(),
            "Local-plan replay accepted a corrupted byEvent summary");
    auto corrupt = localPlan;
    corrupt.nodes.at(box).members[1].omit = true;
    require(!partition::verifyLocalPlan(f.graph, plan, corrupt, 1).empty(),
            "Local-plan replay accepted a removed mixed-node producer");
    auto localOff = partition::LocalOptions{};
    localOff.effectNodes = false;
    const auto noEffectRewrites = partition::buildLocalPlan(f.graph, plan, localOff, 1);
    require(noEffectRewrites.nodes.at(box).members[1] == partition::LocalMember{} &&
            !noEffectRewrites.nodes.at(ownerOf(plan, read)).members.empty(),
            "Disabling effect-node rewrites must leave the mixed box intact");
    emitVerifiedEventPlan(f.design, session, artifacts / "emit-event-mixed");

    runSchedulePass(f.design, session, "grhsim-partition-cones",
                    {"-partition-mode=event-two-layer", "-activity-driven-outputs=1"}, "activityDrivenOutputs=0");
}

void testEventMixedLocalPlanning()
{
    EventFixture f;
    const auto address = f.add(grh::op::bitXor, "array_address", {f.data, f.enable});
    const auto array = f.add(grh::op::registerDecl, "array_state", {}, false);
    grh::setStateLogicalType(f.graph, array,
        LogicalType{ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto arrayRead = f.add(grh::op::registerReadArrayPort, "dynamic_array_read", {f.value(address)});
    f.graph.setAttr(arrayRead, "regSymbol", std::string("array_state"));
    const auto scalarRead = f.read("scalar_read", "reg");
    const auto earlyPrivate = f.invert("early_private_write_data", f.value(scalarRead));
    const auto arrayData = f.add(grh::op::bitXor, "array_write_data", {f.value(arrayRead), f.data});
    const auto arrayWrite = f.add(sim::op::registerWriteArrayPort, "array_write",
        {f.value(f.clk), f.enable, f.value(address), f.value(arrayData)}, false);
    f.graph.setAttr(arrayWrite, "regSymbol", std::string("array_state"));
    f.graph.setAttr(arrayWrite, "writerOrder", int64_t{0});
    const auto groupData = f.add(grh::op::bitXor, "group_write_data", {f.value(earlyPrivate), f.data});
    const auto boundary = f.add(grh::op::bitOr, "published_write_data", {f.value(scalarRead), f.enable});
    const auto secondWrite = f.write("second_write", "reg", f.clk, f.enable, f.value(boundary), 1);
    const auto firstWrite = f.write("first_write", "reg", f.clk, f.enable, f.value(groupData), 0);
    for (const auto write : {firstWrite, secondWrite})
        f.graph.setAttr(write, simplify::writeGroupAttr, int64_t{7});
    // This synthetic member list exercises read versions directly. Stage two
    // separately requires all same-state reads to precede their writes.
    const auto postWriteRead = f.read("scalar_read_after_writes", "reg");
    const auto beforeCall = f.add(grh::op::bitXor, "before_call", {f.data, f.enable});
    const auto beforeMux = f.add(grh::op::mux, "before_call_mux",
        {f.enable, f.value(beforeCall), f.value(postWriteRead)});
    const auto firstCall = f.task("first_call", "$display", f.clk, beforeMux, true);
    const auto afterCall = f.add(grh::op::bitXor, "after_call", {f.data, f.enable});
    const auto afterMux = f.add(grh::op::mux, "after_call_mux",
        {f.enable, f.value(afterCall), f.value(scalarRead)});
    const auto secondCall = f.task("second_call", "$display", f.clk, afterMux, true);
    const auto published = f.add(grh::op::bitOr, "published_value", {f.value(scalarRead), f.value(afterCall)});
    f.graph.bindOutputPort("out", f.value(published));

    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.capacity = 1;
    schedule.compute = {0};
    schedule.boundaries.push_back({f.value(boundary), 0, {}, true});
    schedule.cones.visible = {f.value(scalarRead), f.value(published)};
    schedule.nodes.push_back({partition::NodeKind::Combinational, {},
        {address, arrayRead, scalarRead, earlyPrivate, arrayData, arrayWrite, groupData, boundary,
         firstWrite, secondWrite, postWriteRead, beforeCall, beforeMux, firstCall, afterCall, afterMux,
         secondCall, published}});
    const auto& members = schedule.nodes.front().members;
    const auto indexOf = [&](OperationId operation) {
        return static_cast<std::size_t>(std::ranges::find(members, operation) - members.begin());
    };
    const auto executionOrder = [&](const partition::LocalNode& node) {
        std::vector<OperationId> order;
        const auto append = [&](std::size_t member) {
            if (!node.members[member].omit)
                order.push_back(members[member]);
        };
        for (std::size_t i = 0; i < members.size(); ++i) {
            if (node.guards) {
                const auto& guards = *node.guards;
                const auto run = std::ranges::find(guards.runs, i, &partition::WriteGroupRun::begin);
                if (run != guards.runs.end())
                    std::ranges::for_each(run->producers, append);
                if (const auto producers = guards.producers.find(members[i]); producers != guards.producers.end())
                    std::ranges::for_each(producers->second, append);
                const auto results = f.graph.opResults(members[i]);
                if (results.size() == 1 && guards.deferred.contains(results.front()))
                    continue;
            }
            append(i);
        }
        return order;
    };

    const auto plan = partition::buildLocalPlan(f.graph, schedule, {}, 1);
    require(partition::verifyLocalPlan(f.graph, schedule, plan, 1).empty(),
            "The mixed event local plan failed independent replay");
    require(std::ranges::all_of(plan.byKind, [](const auto& stats) { return stats.members == 0; }),
            "Event local statistics must not project mixed boxes through NodeKind");
    const auto& node = plan.nodes.front();
    require(node.guards && node.guards->runs == std::vector{partition::WriteGroupRun{
                indexOf(firstWrite), indexOf(secondWrite) + 1, 7, f.enable, {indexOf(earlyPrivate), indexOf(groupData)}}} &&
            node.guards->producers.at(arrayWrite) == std::vector{indexOf(arrayRead), indexOf(arrayData)} &&
            node.guards->deferred == partition::LocalValues{f.value(earlyPrivate), f.value(groupData),
                                                           f.value(arrayRead), f.value(arrayData)},
            "Independent guard cones must retain their snapshots and leave the write address outside");
    require(executionOrder(node) == std::vector{address, scalarRead, arrayRead, arrayData,
                arrayWrite, boundary, earlyPrivate, groupData, firstWrite, secondWrite, postWriteRead, beforeCall,
                beforeMux, firstCall, afterCall, afterMux, secondCall, published},
            "The effective order must preserve address, read snapshots, writerOrder, calls and publications");
    require(!node.members[indexOf(postWriteRead)].replacement &&
            node.canonical(f.value(postWriteRead)) != node.canonical(f.value(scalarRead)),
            "A write-after-read state version was incorrectly replaced by the earlier snapshot");
    require(node.canonical(f.value(beforeCall)) != node.canonical(f.value(afterCall)),
            "Common-subexpression reuse crossed an external-effect boundary");
    require(node.conditions.empty(), "Condition caching crossed an external-effect boundary");
    std::vector<std::size_t> enableLoads;
    for (const auto& cache : node.loads)
        if (cache.value == f.enable)
            enableLoads.push_back(cache.member);
    require(enableLoads == std::vector{indexOf(beforeCall), indexOf(afterCall)},
            "Load caching must use independent cache entries before and after the call");

    const partition::LocalOptions off{.widths = false, .cse = false, .dead = false, .selects = false,
        .loads = false, .knownBits = false, .wideSlices = false, .aggregates = false, .effectNodes = false};
    const auto disabled = partition::buildLocalPlan(f.graph, schedule, off, 1);
    const auto& disabledNode = disabled.nodes.front();
    require(partition::verifyLocalPlan(f.graph, schedule, disabled, 1).empty() &&
            std::ranges::all_of(disabledNode.members, [](const auto& member) {
                return member == partition::LocalMember{};
            }) && executionOrder(disabledNode) == members && !disabledNode.guards &&
            disabledNode.loads.empty() && disabledNode.conditions.empty(),
            "Disabling all local options must keep the original mixed-box execution and an empty rewrite plan");
    auto corrupt = plan;
    corrupt.nodes.front().members[indexOf(arrayRead)].omit = true;
    require(!partition::verifyLocalPlan(f.graph, schedule, corrupt, 1).empty(),
            "Replay verification accepted an omitted mixed-box array snapshot");

    const auto report = [](std::string_view mode, const partition::LocalPlan& local) {
        const auto& stats = local.stats;
        const auto& guards = local.nodes.front().guards;
        std::cout << "R11 mixed local " << mode << " members=" << stats.members
                  << " width=" << stats.maskElisions << " cse=" << stats.cse << " copy=" << stats.copy
                  << " dead=" << stats.dead << " loads=" << stats.loadElisions
                  << " conditions=" << stats.conditionElisions << " select_logic=" << stats.selectLogic
                  << " select_chains=" << stats.selectChains << " aggregateReads=" << stats.aggregateReads
                  << " aggregateWrites=" << stats.aggregateWrites << " guard_runs="
                  << (guards ? guards->runs.size() : 0) << '\n';
    };
    report("enabled", plan);
    report("disabled", disabled);
}

void testHandBuiltEventMixedPlanRoundTrip()
{
    EventFixture f;
    const auto address = f.add(grh::op::bitXor, "array_address", {f.data, f.enable});
    const auto array = f.add(grh::op::registerDecl, "array_state", {}, false);
    grh::setStateLogicalType(f.graph, array, LogicalType{ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto arrayRead = f.add(grh::op::registerReadArrayPort, "array_read", {f.value(address)});
    f.graph.setAttr(arrayRead, "regSymbol", std::string("array_state"));
    const auto scalarRead = f.read("scalar_read", "reg");
    const auto exported = f.add(grh::op::bitXor, "exported", {f.value(scalarRead), f.enable});
    const auto arrayWrite = f.add(sim::op::registerWriteArrayPort, "array_write",
        {f.value(f.clk), f.enable, f.value(address), f.value(arrayRead)}, false);
    f.graph.setAttr(arrayWrite, "regSymbol", std::string("array_state"));
    f.graph.setAttr(arrayWrite, "writerOrder", int64_t{0});
    const auto data = f.add(grh::op::bitXor, "write_data", {f.value(exported), f.value(arrayRead)});
    const auto firstWrite = f.write("first_write", f.clk, data);
    const auto secondWrite = f.write("second_write", f.clk, data);
    for (const auto write : {firstWrite, secondWrite})
        f.graph.setAttr(write, simplify::writeGroupAttr, int64_t{7});
    const auto display = f.task("display", "$strobe", f.clk, scalarRead, true);
    f.graph.setAttr(display, "eventEdge", std::vector<std::string>{"posedge"});
    const auto import = f.add(grh::op::dpicImport, "foreign", {}, false);
    f.graph.setAttr(import, "argsName", std::vector<std::string>{"d"});
    f.graph.setAttr(import, "argsDirection", std::vector<std::string>{"input"});
    f.graph.setAttr(import, "argsWidth", std::vector<int64_t>{1});
    f.graph.setAttr(import, "argsSigned", std::vector<bool>{false});
    f.graph.setAttr(import, "hasReturn", true);
    f.graph.setAttr(import, "returnWidth", int64_t{1});
    f.graph.setAttr(import, "returnSigned", false);
    const auto call = f.add(sim::op::dpicCall, "call", {f.value(f.clk), f.enable, f.value(scalarRead)});
    f.graph.setAttr(call, "targetImportSymbol", std::string("foreign"));
    f.graph.setAttr(call, "procKind", std::string("always"));
    f.graph.setAttr(call, "hasTiming", true);
    f.graph.setAttr(call, "eventDriven", true);
    const auto heldDerived = f.add(grh::op::bitNot, "held_derived", {f.value(call)});
    f.graph.setValueSymbol(f.value(heldDerived), f.graph.internSymbol("out"));
    f.graph.setValueSymbol(f.value(exported), f.graph.internSymbol("exported_value"));
    f.graph.setValueSymbol(f.value(scalarRead), f.graph.internSymbol("scalar"));
    f.graph.setValueSymbol(f.value(arrayRead), f.graph.internSymbol("array"));
    f.graph.bindOutputPort("out", f.value(heldDerived));
    f.graph.bindOutputPort("exported", f.value(exported));
    f.graph.bindOutputPort("scalar", f.value(scalarRead));
    f.graph.bindOutputPort("array", f.value(arrayRead));

    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.capacity = 1;
    schedule.cones = partition::classifyConesForAnalysis(f.graph, 1, false, true);
    partition::coarsenGraph(f.graph, schedule, 1);
    const auto root = std::ranges::find(schedule.units, firstWrite);
    require(root != schedule.units.end(), "The mixed fixture write must be a Compute unit");
    const auto firstRootIndex = static_cast<uint32_t>(root - schedule.units.begin());
    schedule.semanticOwners.resize(schedule.units.size(), firstRootIndex);
    auto& node = schedule.nodes.emplace_back();
    node.members = {address, arrayRead, scalarRead, exported, arrayWrite, data, firstWrite, secondWrite, display, call};
    node.snEvent = partition::Event{EventKind::Gate, {f.clk}};
    partition::setEventNodeLegacyFields(f.graph, node);
    schedule.compute = {0};
    schedule.states = {{partition::stateDeclaration(f.graph, scalarRead), {0}, {0}, {}}, {array, {0}, {0}, {}}};
    partition::buildBoundaries(f.graph, schedule, 1);
    require(schedule.cones.visible == std::vector{f.value(call)} &&
            std::ranges::any_of(schedule.boundaries, [&](const auto& boundary) {
                return boundary.value == f.value(call) && boundary.producer == 0 && boundary.output;
            }), "The DPI result must publish from the mixed box to Output");

    const auto install = [&](SessionStore& session) {
        session.emplace(partition::scheduleSessionKey(f.graph),
            std::make_unique<SessionSlotValue<partition::SessionSchedule>>(
                partition::SessionSchedule{f.design.instanceId(), f.graph.id(), f.design.revision(), schedule}));
    };
    SessionStore memorySession;
    install(memorySession);
    runSchedulePass(f.design, memorySession, "grhsim-partition-verify-events", {"-in-memory"});
    const auto& memoryPlan = prepareVerifiedSchedule(f.design, memorySession);
    require(!f.graph.metadata(partition::checkpointMetadata), "The mixed box memory route published a checkpoint");
    const auto& local = requireSessionValue<transform::event_staged::SessionPlan>(
        &memorySession, transform::event_staged::planSessionKey(f.graph)).local.value();
    const auto& guards = local.nodes.front().guards;
    require(local.stats.aggregateWrites == 1 && guards && guards->runs.size() == 1 &&
            memoryPlan.nodes.front().members[guards->runs.front().begin] == firstWrite &&
            memoryPlan.nodes.front().members[guards->runs.front().end - 1] == secondWrite,
            "The verified full mixed box must plan its array write and shared guard");

    const std::filesystem::path artifacts(WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR);
    const auto checkpoint = artifacts / "schedule-v2-event-hand-built-mixed.json";
    std::filesystem::create_directories(artifacts);
    SessionStore checkpointSession;
    install(checkpointSession);
    const auto checkpointOption = "-checkpoint=" + checkpoint.string();
    runSchedulePass(f.design, checkpointSession, "grhsim-partition-verify-events", {"-in-memory", checkpointOption});
    auto reloaded = LoadJson().loadFile(checkpoint);
    SessionStore diskSession;
    const auto& diskPlan = prepareVerifiedSchedule(reloaded, diskSession);
    const auto& diskGraph = *reloaded.findGraph("top");
    requireSamePlan(f.graph, memoryPlan, diskGraph, diskPlan);
    requireSameEventLocalPlan(f.graph, memorySession, diskGraph, diskSession);
    const auto& memoryShape = requireSessionValue<transform::event_staged::SessionPlan>(
        &memorySession, transform::event_staged::planSessionKey(f.graph)).shape.value();
    require(memoryShape.boundarySlots.size() == memoryPlan.boundaries.size(),
            "Every event boundary must have a declared persistent slot");
    const auto boundaryIndex = [&](ValueId value) {
        const auto found = std::ranges::find(memoryPlan.boundaries, value, &partition::Boundary::value);
        require(found != memoryPlan.boundaries.end(), "Expected value has no Compute boundary");
        return static_cast<std::size_t>(found - memoryPlan.boundaries.begin());
    };
    const auto outputSlotFor = [&](ValueId value) -> std::string_view {
        const auto found = std::ranges::find(memoryShape.outputValueSlots, value,
            &std::pair<ValueId, std::string>::first);
        require(found != memoryShape.outputValueSlots.end(), "Expected value has no Output phase slot");
        return found->second;
    };
    const auto exportedBoundary = boundaryIndex(f.value(call));
    require(memoryShape.nodes.front().size() > 0 &&
            memoryShape.boundarySlots[exportedBoundary].starts_with("grh_storage_") &&
            std::ranges::any_of(memoryShape.nodes.front(), [&](const emit::Statement& statement) {
                return statement.operation == call &&
                       statement.code.find(memoryShape.boundarySlots[exportedBoundary] + " =") != std::string::npos;
            }), "The mixed write box must publish its DPI result to a Compute boundary slot");
    const auto privateValue = f.value(data);
    require(std::ranges::any_of(memoryShape.nodes.front(), [&](const emit::Statement& statement) {
                return statement.code.find("grh_l_" + std::to_string(privateValue.index)) != std::string::npos;
            }), "A private mixed-box value must remain in local storage");
    const auto callBoundary = boundaryIndex(f.value(call));
    const auto callStatement = std::ranges::find(memoryShape.nodes.front(), call, &emit::Statement::operation);
    require(callStatement != memoryShape.nodes.front().end() &&
            callStatement->code.find("if (") != std::string::npos &&
            callStatement->code.find(memoryShape.boundarySlots[callBoundary] + " =") != std::string::npos,
            "The edge-triggered DPI return slot must update inside the call guard");
    require(std::ranges::none_of(memoryShape.boundaryValues, [&](ValueId value) {
                return value == f.value(scalarRead);
            }), "Output-only state reads must not acquire Compute boundary slots");
    const auto scalarOutput = std::ranges::find(memoryShape.afterOutput, f.value(scalarRead),
                                                 &emit::Statement::servedValue);
    require(scalarOutput != memoryShape.afterOutput.end() &&
            scalarOutput->code.find(outputSlotFor(f.value(scalarRead))) != std::string::npos,
            "The output port must publish its Output phase state read");
    auto brokenBoundary = memoryShape;
    brokenBoundary.boundarySlots[exportedBoundary] = "grh_storage_999[999]";
    const auto& memoryLocal = requireSessionValue<transform::event_staged::SessionPlan>(
        &memorySession, transform::event_staged::planSessionKey(f.graph)).local.value();
    require(!partition::verifyShape(f.graph, memoryPlan, brokenBoundary, 1, &memoryLocal).empty(),
            "verifyShape accepted an undeclared boundary slot");
    auto brokenPort = memoryShape;
    brokenPort.afterOutput.front().code = "model_.wrong = 0;\n";
    require(!partition::verifyShape(f.graph, memoryPlan, brokenPort, 1, &memoryLocal).empty(),
            "verifyShape accepted a broken afterOutput port binding");
    auto missingOutputSource = memoryShape;
    std::erase_if(missingOutputSource.outputValueSlots, [&](const auto& slot) {
        return slot.first == f.value(heldDerived);
    });
    const auto outputIssues = partition::verifyShape(f.graph, memoryPlan, missingOutputSource, 1, &memoryLocal);
    require(std::ranges::any_of(outputIssues, [](const auto& issue) {
                return issue.find("Output phase slots do not cover") != std::string::npos ||
                       issue.find("has no Output phase source") != std::string::npos;
            }), "verifyShape accepted a missing Output/Compute source mapping");
    const auto& diskShape = requireSessionValue<transform::event_staged::SessionPlan>(
        &diskSession, transform::event_staged::planSessionKey(diskGraph)).shape.value();
    requireSameShape(memoryShape, diskShape);
}

const std::string& activityStatement(std::span<const emit::Statement> statements, OperationId op)
{
    const auto site = std::ranges::find(statements, op, &emit::Statement::operation);
    require(site != statements.end(), "Missing activity fixture statement for operation " + std::to_string(op.index));
    return site->code;
}

std::size_t countText(std::string_view code, std::string_view token)
{
    std::size_t count = 0;
    for (auto pos = code.find(token); pos != std::string_view::npos; pos = code.find(token, pos + token.size()))
        ++count;
    return count;
}

void testEventWriteCones()
{
    for (const auto combine : {grh::op::bitAnd, grh::op::bitOr}) {
        EventFixture counters;
        const auto position = counters.input("position");
        const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
        counters.graph.setValueLogicalType(position, byte);
        const auto literal = [&](unsigned value) {
            const auto code = std::to_string(value);
            const auto op = counters.add(grh::op::constant, "limit_" + code, {});
            counters.graph.setValueLogicalType(counters.value(op), byte);
            counters.graph.setAttr(op, "constValue", "8'd" + code);
            return counters.value(op);
        };
        const auto first = literal(3), middle = literal(8), last = literal(12);
        const auto interval = [&](const std::string& name, ValueId lower, ValueId upper) {
            const auto from = counters.add(grh::op::ge, name + "_ge", {position, lower});
            const auto to = counters.add(grh::op::lt, name + "_lt", {position, upper});
            const auto test = counters.add(combine, name, {counters.value(from), counters.value(to)});
            return counters.value(test);
        };
        const auto clear = counters.write("clear", "reg", counters.clk, counters.enable, counters.enable);
        counters.write("one", "reg", counters.clk, interval("early", first, middle), counters.data, 1);
        counters.write("two", "reg", counters.clk, interval("late", middle, last), counters.enable, 2);
        const auto schedule = runEventTwoLayerPartition(counters);
        const auto local = partition::buildLocalPlan(counters.graph, schedule, {}, 1);
        const auto shape = partition::planShape(counters.design, counters.graph, schedule, 1, 64, false, &local,
                                                true, false, true, true, false, 64);
        const auto& statements = shape.nodes.at(ownerOf(schedule, clear));
        const bool guarded = std::ranges::any_of(statements, [](const auto& statement) {
            return !statement.operation && statement.code.find(" - 3ULL) < 9ULL)") != std::string::npos;
        });
        const auto guard = shape.privateWrites.find(ownerOf(schedule, clear));
        const bool flush = guard != shape.privateWrites.end() && guard->second.flushBeforeClose < statements.size();
        require(partition::verifyShape(counters.graph, schedule, shape, 1, &local).empty() &&
                flush == !detail::firrtlProvenanceEnabled() &&
                (!flush || guarded == !guard->second.index.empty()) &&
                guarded == (combine == grh::op::bitAnd && !detail::firrtlProvenanceEnabled()),
                "Only a disjunction of proven bounds can guard all private comparisons");
    }

    EventFixture f;
    const auto old = f.read("old_q", "reg");
    const auto update = f.invert("update", f.value(old));
    const auto first = f.write("clear", "reg", f.clk, f.data, f.data, 0);
    const auto second = f.write("sample", "reg", f.clk, f.enable, f.value(update), 1);
    const auto addr = f.invert("address", f.enable);
    const auto mask = f.invert("mask", f.data);
    const auto enable = f.invert("enable_value", f.enable);
    const auto shared = f.add(grh::op::bitAnd, "shared", {f.value(addr), f.value(mask)});
    const auto data = f.add(grh::op::bitXor, "payload", {f.value(shared), f.value(enable)});
    const auto array = f.add(grh::op::registerDecl, "array", {}, false);
    grh::setStateLogicalType(f.graph, array, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto write = f.add(sim::op::registerWriteArrayMaskPort, "array_write",
        {f.value(f.clk), f.value(enable), f.value(addr), f.value(data), f.value(mask)}, false);
    f.graph.setAttr(write, "regSymbol", std::string("array"));
    f.graph.setAttr(write, "writerOrder", int64_t{0});
    partition::Node node{partition::NodeKind::Combinational, {},
                         {old, update, first, second, addr, mask, enable, shared, data, write}};
    const auto guards = partition::planGuardedWrites(f.graph, node, {}, true);
    require(guards.producers.at(second) == std::vector<std::size_t>{0, 1} &&
            guards.producers.at(write) == std::vector<std::size_t>{7, 8} && guards.deferred.size() == 4 &&
            guards.requiredMergeSpan == 2, "Sink entry reads only within a merged span");
    const auto shortSpan = partition::planGuardedWrites(f.graph, node, {}, true, nullptr,
                                                         partition::GuardPurpose::Lowering, 1);
    require(shortSpan.producers.at(second) == std::vector<std::size_t>{1} && !shortSpan.requiredMergeSpan,
            "A short segment must retain the entry read before the first write");
    const auto cost = partition::planGuardedWrites(f.graph, node, {}, true, nullptr,
                                                  partition::GuardPurpose::PackingCost);
    require(cost.deferred.empty(), "Stage-three motion must not change the packing cost model");
    const auto barrier = f.task("barrier", "$display", f.clk, old, true);
    node.members.insert(node.members.begin() + 3, barrier);
    require(!partition::planGuardedWrites(f.graph, node, {}, true).producers.contains(second),
            "A write-private cone cannot move past a task");
}

void testSharedWriteCones()
{
    EventFixture f;
    const auto old = f.read("old", "reg");
    const auto sum = f.add(grh::op::bitXor, "sum", {f.value(old), f.data});
    const auto other = f.input("other");
    const auto first = f.write("first", "reg", f.clk, f.enable, f.value(sum), 0);
    const auto last = f.write("last", "reg", f.clk, other, f.value(sum), 1);
    const auto schedule = runEventTwoLayerPartition(f);
    const auto id = ownerOf(schedule, first);
    const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
    const auto& guards = local.nodes.at(id).guards;
    require(guards && guards->shared.size() == 1 && guards->shared[0].enables.size() == 2 &&
            guards->shared[0].producers == std::vector<std::size_t>{0, 1} &&
            partition::verifyLocalPlan(f.graph, schedule, local, 1).empty(),
            "Both writes must share one preparation, including the old-state read");
    for (const auto limit : {1, 64}) {
        const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local,
                                                 true, false, true, true, false, limit);
        const auto& body = shape.nodes.at(id);
        const auto test = std::ranges::find_if(body, [](const auto& s) {
            return s.code.find(" || ") != std::string::npos;
        });
        require(test < std::ranges::find(body, first, &emit::Statement::operation) &&
                activityStatement(body, sum) == "\n" &&
                partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(),
                "Emit one OR before either write and retain the original member slots");
    }
    const auto earlier = f.write("prior", "reg", f.clk, f.data, f.data, 2);
    partition::Node node{partition::NodeKind::Combinational, {}, {old, sum, earlier, first, last}};
    auto plan = partition::planGuardedWrites(f.graph, node, {}, true);
    require(plan.shared.size() == 1 && plan.shared.front().producers == std::vector<std::size_t>{0, 1},
            "A shared read may cross an uncommitted candidate update");
    f.declareRegister("other_reg");
    f.graph.setAttr(last, "regSymbol", std::string("other_reg"));
    plan = partition::planGuardedWrites(f.graph, node, {}, true);
    require(plan.shared.size() == 1 && plan.shared.front().producers == std::vector<std::size_t>{1},
            "Do not move a read whose last owner follows the commit");
    f.graph.setAttr(last, "regSymbol", std::string("reg"));
    node.members[2] = first;
    node.members[3] = f.task("barrier", "$display", f.clk, old, true);
    require(partition::planGuardedWrites(f.graph, node, {}, true).shared.empty(),
            "A union cannot straddle an external effect");
    node.members = {old, sum, first, last};
    f.graph.replaceOperand(last, 1, f.enable);
    plan = partition::planGuardedWrites(f.graph, node, {}, true);
    require(plan.shared.empty() && plan.runs.size() == 1 && plan.runs.front().enable == f.enable &&
            plan.runs.front().begin == 2 && plan.runs.front().end == 4 &&
            plan.runs.front().producers == std::vector<std::size_t>{1} && !plan.deferred.contains(f.value(old)),
            "Unmarked same-enable writes should share one run and its preparation");

    const auto late = f.invert("late", other);
    node.members.insert(node.members.begin() + 3, late);
    f.graph.replaceOperand(last, 1, f.value(late));
    require(partition::planGuardedWrites(f.graph, node, {}, true).shared.empty(),
            "A later write enable must be available at the first write");

    const auto bounded = [](int ports, int enables, int length) {
        EventFixture g;
        partition::Node box;
        auto data = g.data;
        for (int i = 0; i < length; ++i) {
            const auto op = g.invert("step_" + std::to_string(i), data);
            box.members.push_back(op);
            data = g.value(op);
        }
        std::vector<ValueId> inputs;
        for (int i = 0; i < enables; ++i)
            inputs.push_back(g.input("enable_" + std::to_string(i)));
        for (int i = 0; i < ports; ++i)
            box.members.push_back(g.write("port_" + std::to_string(i), "reg", g.clk, inputs[i % enables], data, i));
        return partition::planGuardedWrites(g.graph, box, {}, true).sharedValues.size();
    };
    require(bounded(8, 4, 513) == 512 && bounded(9, 2, 1) == 0 && bounded(5, 5, 1) == 0,
            "Enforce the per-block producer, owner and distinct enable limits");
}

void testEventConstantWrites()
{
    for (const auto split : {false, true}) {
        EventFixture priority;
        auto prior = priority.input("original");
        const auto literal = priority.add(grh::op::constant, "always", {});
        priority.graph.setAttr(literal, "constValue", std::string("1'b1"));
        partition::Schedule chain;
        chain.partitionMode = partition::PartitionMode::EventTwoLayer;
        auto& box = chain.nodes.emplace_back();
        for (std::size_t index = 0; index < 6; ++index) {
            const auto key = std::to_string(index);
            const auto control = priority.input("control_" + key);
            const auto select = priority.add(grh::op::mux, "select_" + key, {control, priority.value(literal), prior});
            box.members.push_back(select);
            prior = priority.value(select);
            if (index == 2 && split) chain.cones.visible.push_back(prior);
        }
        chain.cones.visible.push_back(prior);
        const auto plan = partition::buildLocalPlan(priority.graph, chain, {}, 1);
        const auto& local = plan.nodes.front();
        const auto* expression = local.expression(local.members.back());
        const bool folded = expression && expression->priorityFallback && expression->parts.size() == 6;
        require(folded == (!split && !detail::firrtlProvenanceEnabled()) &&
                plan.stats.dead == (folded ? 5 : 0),
                "Merge equal priority arms only through unobserved intermediate selections");
    }
    EventFixture f;
    const auto typed = [&](OperationId op, int width, bool sign = false) {
        f.graph.setValueLogicalType(f.value(op), {ValueType::Logic, width, sign, LogicDomain::TwoState, {}});
        return f.value(op);
    };
    const auto bits = f.add(grh::op::constant, "negative", {});
    f.graph.setAttr(bits, "constValue", std::string("4'hf"));
    const auto negative = typed(bits, 4, true);
    const auto full = typed(f.add(grh::op::assign, "extended", {negative}), 8);
    const auto positive = typed(f.add(grh::op::assign, "unsigned_extension", {full}), 16);
    const auto yes = typed(f.add(grh::op::assign, "yes", {positive}), 1);
    const auto mux = f.add(grh::op::mux, "pick", {f.data, yes, f.enable});
    const auto test = f.add(grh::op::eq, "same", {positive, positive});
    partition::Schedule synthetic;
    synthetic.partitionMode = partition::PartitionMode::EventTwoLayer;
    synthetic.nodes.push_back({partition::NodeKind::Combinational, {}, {mux, test}});
    synthetic.cones.visible = {f.value(mux), f.value(test)};
    synthetic.boundaries.push_back({positive, 0, {}, true});
    const auto facts = partition::buildLocalPlan(f.graph, synthetic, {}, 1);
    require(facts.nodes.front().members[0].select == partition::LocalSelect::Or &&
            facts.nodes.front().loads.empty(), "Cross-node constant arms must fold without loads");

    const auto target = [&](std::string name, int width) {
        const auto state = f.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(f.graph, state, {ValueType::Logic, width, false, LogicDomain::TwoState, {}});
    };
    target("byte", 8);
    target("word", 16);
    target("counter", 64);
    const auto write = f.add(sim::op::registerWriteMaskPort, "full_write",
        {f.value(f.clk), yes, full, full}, false);
    f.graph.setAttr(write, "regSymbol", std::string("byte"));
    f.graph.setAttr(write, "writerOrder", int64_t{0});
    const auto wide = f.write("wide_write", "word", f.clk, yes, positive);
    const auto counter = f.write("counter_write", "counter", f.clk, yes, positive);
    f.write("use_mux", "reg", f.clk, f.value(test), f.value(mux));
    const auto schedule = runEventTwoLayerPartition(f);
    const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
    const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local);
    for (const auto op : {write, wide}) {
        const auto& code = activityStatement(shape.nodes.at(ownerOf(schedule, op)), op);
        require(code.find("0xffULL") != std::string::npos && code.find(" != 0)") == std::string::npos &&
                code.find(" & ~") == std::string::npos && code.find("next !=") == std::string::npos &&
                code.find("grh_state_") != std::string::npos,
                "Signed then unsigned extension must produce 0xff without full-mask RMW or enable test: " + code);
    }
    emit::ActivityPlan activity;
    activity.eventTwoLayer = true;
    activity.topWordMask.push_back(3);
    activity.states.push_back({0, 1});
    activity.stateWords.push_back({0, 1, 1});
    const auto masked = [&] {
        return partition::useBranchlessStateWrite(f.graph, counter,
            grh::stateLogicalType(f.graph, f.graph.findOperation("counter")), activity, 0, 0, false);
    };
    require(!masked(), "Preserve the guard for continuously enabled 64-bit self-only writes");
    require(!partition::useBranchlessStateWrite(f.graph, wide,
                grh::stateLogicalType(f.graph, f.graph.findOperation("word")), activity, 0, 0, false),
            "A narrow always-enabled self-only counter must keep its comparison");
    activity.stateWords.front().readers |= 2;
    require(masked(), "Another local reader should allow a masked counter write");
    activity.gsimByteDispatch = true;
    activity.preciseRoundContinuation = true;
    const auto publish = [&](std::size_t slot) {
        return activity.stateChanged(0, slot, {}, {}, counter, "change_mask");
    };
    const auto localBytes = publish(0);
    require(localBytes.find("pendingByte |= ") != std::string::npos &&
            localBytes.find("change_mask & 3ULL") != std::string::npos &&
            localBytes.find("again |= ") != std::string::npos, "Lost masked same-byte publication");
    require(publish(64).find("again |= activateBackward(0, change_mask & 3ULL, ") != std::string::npos,
            "The backward Top word must request a round only on changed bits");
    activity.topWordMask[0] = 0;
    require(publish(64) == "activateWord(0, change_mask & 3ULL);\n", "Lost masked remote activation");
    const auto remote = activity.publishWord({1, (1ULL << 60) | 3, 1}, 128, {}, {}, "change_mask", "change_bit");
    require(remote.starts_with("again |= activateBackward(1, change_mask & ") &&
            remote.find("active_[") == remote.npos &&
            activity.publishWord({1, 257}, 0, {}, {}).starts_with("activateWord(1, "),
            "Cross-word masks spanning two bytes require one word update");
    require(activity.publishWord({1, 1ULL << 63}, 0, {}, {}) == "Sync::orByte(active_[15], 128U);\n",
            "Constant publication did not use a byte immediate");
}

void testPublicationCosts()
{
    using Activity = emit::ActivityPlan;
    const auto check = [](std::vector<Activity::WordMask> words, uint32_t count, bool grouped,
                          bool dirty = false) {
        emit::Shape shape;
        auto& activity = shape.activity;
        activity.eventTwoLayer = activity.gsimByteDispatch = true;
        activity.values.resize(count);
        partition::shape_detail::PublicationPlanner planner(shape, 0);
        for (uint32_t i = 0; i < count; ++i) {
            const ValueId value{i + 1};
            activity.values[i].words = words;
            if (dirty) activity.eventValueBlocks[value] = {0};
            planner.value(value, OperationId{i + 1}, i, {ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
        }
        Activity::NodePublications plan;
        planner.finish(plan);
        require(plan.groups.size() == (grouped ? 1 : 0) &&
                (!grouped || plan.groups.front().operations.size() == count),
                "Incorrect publication cost threshold");
        if (grouped || count == 1) {
            require(plan.words.empty(), "A single tail must publish directly");
            return;
        }
        require(plan.words == words, "Ungrouped sites must count separately for every target word");
        for (const auto& word : words) {
            const auto code = activity.publishWord(word, 0, plan.words, {}, "change_mask");
            require(code.starts_with("grh_active_mask_0_" + std::to_string(word.word) + " |= "),
                    "Repeated single-target notifications lost their accumulator");
        }
    };
    check({{1, 512}}, 2, false);
    check({{1, 257}}, 2, false);
    check({{1, 512}}, 3, true);
    check({{1, 256}}, 3, false);
    check({{1, 256}}, 4, true);
    check({{1, 256, 256}}, 3, true);
    check({{1, 1}, {2, 2}}, 2, false);
    check({{1, 1}, {2, 2}}, 3, true);
    check({{1, 1, 1}, {2, 2}}, 2, true);
    check({{1, 1}, {2, 257}}, 2, true);
    check({{1, 1}}, 2, true, true);
    check({{1, 1}, {2, 2}, {3, 4}}, 1, false);
    check({{1, 1}, {2, 2}, {3, 4}}, 2, true);
}

void testEventSingleLeafCommit()
{
    for (const auto writes : {0, 1, 2, 4}) {
        const bool observed = writes != 0;
        EventFixture f;
        const auto bank = f.add(grh::op::registerDecl, "bank", {}, false);
        grh::setStateLogicalType(f.graph, bank, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
        const auto index = f.input("index");
        const auto write = f.add(sim::op::registerWriteArrayPort, "update",
            {f.value(f.clk), f.enable, index, f.data}, false);
        f.graph.setAttr(write, "regSymbol", std::string("bank"));
        f.graph.setAttr(write, "writerOrder", int64_t{0});
        for (int64_t i = 1; i < writes; ++i) {
            const auto op = f.add(sim::op::registerWriteArrayPort, "update_" + std::to_string(i),
                {f.value(f.clk), f.enable, index, f.data}, false);
            f.graph.setAttr(op, "regSymbol", std::string("bank"));
            f.graph.setAttr(op, "writerOrder", i);
        }
        if (observed) {
            const auto read = f.add(grh::op::registerReadArrayPort, "read", {index});
            f.graph.setAttr(read, "regSymbol", std::string("bank"));
            f.graph.bindOutputPort("result", f.value(read));
            f.graph.bindOutputPort("other", f.data);
        }
        const auto schedule = runEventTwoLayerPartition(f);
        if (writes < 2) {
            for (const bool direct : {false, true}) {
                const auto local = partition::buildLocalPlan(f.graph, schedule, {.aggregates = direct}, 1);
                const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 1, false, &local);
                const auto& code = activityStatement(shape.nodes.at(ownerOf(schedule, write)), write);
                require(partition::verifyShape(f.graph, schedule, shape, 1, &local).empty() &&
                        code.find("cell = ") != code.npos && code.find("if (next !=") == code.npos &&
                        code.find("auto& next") == code.npos &&
                        (code.find("next != cell") != code.npos) == observed &&
                        (code.find("Sync::orFlag(need_output_, (change_mask != 0))") != code.npos) == observed,
                        "Single-leaf store must mask only observable changes: " + code);
            }
            continue;
        }
        const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
        auto shape = partition::planShape(f.design, f.graph, schedule, 1, 1, false, &local);
        const auto node = ownerOf(schedule, write);
        auto& body = shape.nodes.at(node);
        const auto& groups = shape.activity.nodePublications.at(node).groups;
        require(partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(),
                "Invalid ordered cell notifications");
        require(groups.size() == 1 && groups.front().operations.size() == writes && !groups.front().allCommits &&
                !groups.front().target.outputBlocks.empty() &&
                shape.nodeEpilogues[node].find("Sync::orFlag(need_output_, (grh_chg_") != std::string::npos &&
                shape.nodeEpilogues[node].find("if (grh_chg_") == std::string::npos,
                "Repeated guarded cells should share one masked output notification");
        auto& code = std::ranges::find(body, write, &emit::Statement::operation)->code;
        code.replace(code.find("next != cell"), 12, "next == cell");
        require(!partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(),
                "Verification accepted an inverted cell change bit");
    }
}

void testMergedEntryRead()
{
    EventFixture f;
    const auto read = f.read("old", "reg");
    const auto update = f.invert("increment", f.value(read));
    const auto first = f.write("clear", "reg", f.clk, f.data, f.data, 0);
    const auto last = f.write("sample", "reg", f.clk, f.enable, f.value(update), 1);
    const auto schedule = runEventTwoLayerPartition(f);
    const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
    const auto node = ownerOf(schedule, first);
    require(local.nodes[node].guards && local.nodes[node].guards->requiredMergeSpan == 2,
            "Expected the private read to depend on both writes merging");
    for (const auto [limit, counts] : {std::pair{2, false}, {1, false}, {2, true}}) {
        const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, counts, &local,
                                                true, false, true, true, false, limit);
        const auto& body = shape.nodes[node];
        const bool merged = limit == 2 && !counts;
        require(partition::verifyShape(f.graph, schedule, shape, 1, &local).empty() &&
                (activityStatement(body, read).find("grh_state_") == std::string::npos) == merged &&
                (activityStatement(body, last).find("grh_next_") != std::string::npos) == merged,
                "Entry reads must return to their original position when merging is disabled");
    }
}

void testEventScalarCommit()
{
    EventFixture f;
    const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
    grh::setStateLogicalType(f.graph, f.graph.findOperation("reg"), byte);
    const auto mask = f.input("partial_mask");
    const auto initial = f.input("initial_value");
    const auto patch = f.input("patch");
    for (const auto input : {mask, initial, patch}) f.graph.setValueLogicalType(input, byte);
    const auto first = f.write("first", "reg", f.clk, f.enable, initial, 0);
    const auto middle = f.add(sim::op::registerWriteMaskPort, "middle",
        {f.value(f.clk), f.data, patch, mask}, false);
    f.graph.setAttr(middle, "regSymbol", std::string("reg"));
    f.graph.setAttr(middle, "writerOrder", int64_t{1});
    const auto last = f.add(sim::op::registerWriteMaskPort, "last",
        {f.value(f.clk), f.data, mask, initial}, false);
    f.graph.setAttr(last, "regSymbol", std::string("reg"));
    f.graph.setAttr(last, "writerOrder", int64_t{2});
    for (const auto op : {middle, last}) f.graph.setAttr(op, simplify::writeGroupAttr, int64_t{7});
    const auto read = f.read("q_read", "reg");
    f.graph.setValueLogicalType(f.value(read), byte);
    f.task("observer", "$display", f.rst, read, true);
    const auto schedule = runEventTwoLayerPartition(f);
    const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
    const auto node = ownerOf(schedule, first);
    const auto build = [&](bool dynamic, bool perf, bool sample, std::size_t span) {
        return partition::planShape(f.design, f.graph, schedule, 1, 64, dynamic, &local,
                                    true, false, !perf, true, sample, span);
    };
    auto shape = build(false, false, false, 64);
    auto& body = shape.nodes.at(node);
    const auto commit = std::ranges::find(body, last, &emit::Statement::commitWrite);
    require(commit != body.end() &&
            activityStatement(body, first).find(" ? grh_val : grh_next_") != std::string::npos &&
            activityStatement(body, middle).starts_with("const bool grh_write_enabled_") &&
            activityStatement(body, middle).find("grh_next_0 & ~") != std::string::npos &&
            activityStatement(body, last).find("grh_next_0 & ~") != std::string::npos &&
            activityStatement(body, last).find("grh_write_enabled_") != std::string::npos &&
            activityStatement(body, last).find(" ? grh_val : grh_next_") != std::string::npos &&
            commit->code.starts_with("{\nconst auto next = grh_next_") &&
            countText(commit->code, " != grh_state_") == 1 && shape.nodeEpilogues[node].empty() &&
            shape.rewrites.scalarChangeCheckedWrites == 1 &&
            partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(),
            "Sample the enable once, select masked candidates, then publish only the final state");
    commit->code = "\n";
    require(!partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(),
            "Verification must reject a missing scalar commit");
    for (const auto& fallback : {build(true, false, false, 64), build(false, true, false, 64),
                                 build(false, false, true, 64), build(false, false, false, 2)})
        require(fallback.rewrites.scalarChangeCheckedWrites == 3 &&
                std::ranges::none_of(fallback.nodes[node], [](const auto& s) { return bool(s.commitWrite); }),
                "Diagnostics, sampling and excessive spans require port-by-port comparison");
}

void testWriteRunEpilogue()
{
    enum class Case { Private, Mixed, Published, EarlierWrite, Select, TwoRuns };
    for (const auto test : {Case::Private, Case::Mixed, Case::Published, Case::EarlierWrite, Case::Select, Case::TwoRuns}) {
        EventFixture f;
        partition::Schedule schedule;
        schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
        schedule.capacity = 16;
        schedule.nodes.resize(2);
        schedule.compute = {0, 1};
        auto& writer = schedule.nodes[0];
        auto& reader = schedule.nodes[1];
        writer.snEvent = partition::Event{EventKind::Gate, {f.clk}};
        reader.snEvent = partition::Event{EventKind::Gate, {f.rst}};
        const auto prefix = f.invert("payload", f.data);
        writer.members.push_back(prefix);
        if (test == Case::Published)
            reader.members.push_back(f.task("observe", "$display", f.rst, prefix, true));
        const int count = test == Case::Select ? 3 : test == Case::TwoRuns ? 10 : 6;
        for (int i = 0; i < count; ++i) {
            const auto id = std::to_string(i);
            const bool merged = test == Case::Mixed && i == 1;
            const auto state = i == 0 || merged ? "reg" : "r" + id;
            if (!merged) {
                if (i) f.declareRegister(state);
                schedule.states.push_back({f.graph.findOperation(state), {1}, {0}, {}});
                reader.members.push_back(f.read("read_" + id, state));
            }
            const bool other = (test == Case::EarlierWrite && !i) || (test == Case::TwoRuns && i >= 5);
            writer.members.push_back(f.write("write_" + id, state, f.clk, other ? f.data : f.enable,
                                             i ? f.data : f.value(prefix), merged ? 1 : 0));
        }
        schedule.cones = partition::classifyConesForAnalysis(f.graph, 1, false, true);
        for (auto& node : schedule.nodes) partition::setEventNodeLegacyFields(f.graph, node);
        partition::buildBoundaries(f.graph, schedule, 1);
        const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
        const auto build = [&](bool counts, bool perf, bool sample, std::size_t limit) {
            return partition::planShape(f.design, f.graph, schedule, 1, 64, counts, &local,
                                        true, false, !perf, true, sample, limit, true);
        };
        const auto shape = build(false, false, false, 64);
        const auto& body = shape.nodes.front();
        const auto& flushes = shape.privateWrites;
        const bool sink = (test == Case::Private || test == Case::Mixed) && !detail::firrtlProvenanceEnabled();
        require(!shape.nodeEpilogues.front().empty() && flushes.contains(0) == sink &&
                partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(),
                "Only a single branched run with a private prefix may own the box epilogue");
        if (sink) {
            const auto& guard = flushes.at(0);
            require(guard.index.empty() && guard.other.empty() && guard.flushBeforeClose == body.size() - 1 &&
                    body.back().code == "}\n" && shape.nodeDispatchStatements[0] == writer.members.size() &&
                    activityStatement(body, writer.members[1]).starts_with("if ("),
                    "Reuse the original guard without charging a dispatch slot or inventing a range");
            if (test == Case::Mixed)
                require(body[body.size() - 2].commitWrite == writer.members[2],
                        "The final merged commit must update the mask before flushing it");
        }
        if (test == Case::Select)
            require(activityStatement(body, writer.members[1]).starts_with("const bool grh_write_enabled_"),
                    "Do not add a branch around a short select run");
        if (test == Case::Private) {
            for (const auto& fallback : {build(true, false, false, 64), build(false, true, false, 64),
                                         build(false, false, true, 64), build(false, false, false, 2)})
                require(!fallback.privateWrites.contains(0), "Diagnostic and segmented boxes must flush normally");
        }
    }
}

void testStickyEnablePlan()
{
    enum class Case { Direct, And, Or, Mux, Ne, MultiRun, Accumulator, Silent, TrueArmZero, Mask, Not, Always, Five, HighFanout, MultiClock,
                      Top, MultiWriter, Nba, Escapes, Task };
    for (const auto test : {Case::Direct, Case::And, Case::Or, Case::Mux, Case::Ne, Case::MultiRun, Case::Accumulator, Case::Silent, Case::Mask,
                            Case::Not, Case::TrueArmZero, Case::Always, Case::Five, Case::HighFanout, Case::MultiClock,
                            Case::Top, Case::MultiWriter, Case::Nba, Case::Escapes, Case::Task}) {
        EventFixture f;
        auto& g = f.graph;
        partition::Schedule schedule;
        schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
        schedule.capacity = 16;
        schedule.nodes.resize(2);
        schedule.compute = {1, 0}; // Check that mask bits use positions, not node IDs.
        auto& sink = schedule.nodes[0];
        auto& peer = schedule.nodes[1];
        sink.snEvent = partition::Event{EventKind::Gate, {f.clk}};
        peer.snEvent = partition::Event{EventKind::Gate, {f.rst}};
        if (test == Case::MultiClock) sink.snEvent->detectors.push_back(f.rst);
        if (test == Case::Top) sink.snEvent = partition::Event{EventKind::Top, {}};
        const bool accumulator = test == Case::Accumulator || test == Case::Silent;
        peer.members = {f.invert("also_data", f.data)};
        if (test != Case::Silent) peer.members.push_back(f.read("also_reg", "reg"));
        const auto append = [&](OperationId op) {
            sink.members.push_back(op);
            return f.value(op);
        };
        const auto old = append(f.read("self", "reg"));
        const auto other = f.input("other");
        ValueId en = f.enable;
        if (test == Case::And) en = append(f.add(grh::op::bitAnd, "both", {f.data, en}));
        if (test == Case::Or) en = append(f.add(grh::op::logicOr, "either", {other, en}));
        if (test == Case::Not) en = append(f.invert("inverted", en));
        if (test == Case::Task) sink.members.push_back(f.task("effect", "$display", f.clk, f.clk, true));
        if (test == Case::Escapes) peer.members.push_back(f.invert("escape", old));
        if (test == Case::Mux || test == Case::TrueArmZero || test == Case::Ne || test == Case::Always) {
            const auto literal = f.add(grh::op::constant, "literal", {});
            g.setAttr(literal, "constValue", std::string(test == Case::Always ? "1'h1" : "1'h0"));
            const auto zero = append(literal);
            if (test == Case::Always) en = zero;
            if (test == Case::Mux) en = append(f.add(grh::op::mux, "mux", {en, f.data, zero}));
            if (test == Case::TrueArmZero) en = append(f.add(grh::op::mux, "inv_mux", {f.data, zero, en}));
            if (test == Case::Ne) {
                const LogicalType type{ValueType::Logic, 3, false, LogicDomain::TwoState, {}};
                g.setValueLogicalType(en, type);
                g.setValueLogicalType(zero, type);
                en = append(f.add(grh::op::ne, "nonzero", {zero, en}));
            }
        }
        for (unsigned i = 0; i < 6; ++i) {
            const auto suffix = std::to_string(i);
            const std::string name = i ? "r" + suffix : "reg";
            if (i) f.declareRegister(name);
            schedule.states.push_back({g.findOperation(name), {}, {0}, {}});
            const auto data = !i && accumulator ? append(f.add(grh::op::add, "sum", {old, f.data})) :
                              !i ? old : i == 1 ? f.data : f.input("payload" + suffix);
            const auto enable = test == Case::MultiRun && i >= 3 ? other :
                                test == Case::Five && i && i < 5 ? f.input("en" + suffix) : en;
            if (test == Case::Mask && !i) {
                const auto op = f.add(sim::op::registerWriteMaskPort, "masked",
                                      {f.value(f.clk), enable, data, other}, false);
                g.setAttr(op, "regSymbol", name);
                g.setAttr(op, "writerOrder", int64_t{0});
                sink.members.push_back(op);
            } else {
                sink.members.push_back(f.write("write_" + suffix, name, f.clk, enable, data));
            }
        }
        auto& state = schedule.states.front();
        state.readers = {0};
        if (test != Case::Silent) state.readers.push_back(1);
        if (test == Case::MultiWriter || test == Case::Nba) {
            const auto op = f.write("compete", "reg", f.rst, other, f.data, 1);
            if (test == Case::Nba) state.nba.push_back(op);
            else {
                state.writers.push_back(1);
                peer.members.push_back(op);
            }
        }
        if (test == Case::HighFanout || accumulator) {
            for (unsigned i = 0; i < 32; ++i) {
                schedule.compute.push_back(schedule.nodes.size());
                auto& consumer = schedule.nodes.emplace_back();
                consumer.snEvent = partition::Event{EventKind::Gate, {f.clk}};
                consumer.members = {f.invert("stalled_" + std::to_string(i), f.enable)};
            }
        }
        schedule.cones = partition::classifyConesForAnalysis(g, 1, false, true);
        for (auto& node : schedule.nodes) partition::setEventNodeLegacyFields(g, node);
        partition::buildBoundaries(g, schedule, 1);
        const auto local = partition::buildLocalPlan(g, schedule, {}, 1);
        const auto build = [&](bool bytes, bool counts, bool perf, bool sample, std::size_t limit) {
            return partition::planShape(f.design, g, schedule, 2, 64, counts, &local, true, false, !perf,
                                        true, sample, limit, bytes);
        };
        const auto shape = build(true, false, false, false, 64);
        const auto& a = shape.activity;
        const auto label = "sticky case " + std::to_string(static_cast<int>(test));
        const bool eligible = test <= Case::Mask && !detail::firrtlProvenanceEnabled();
        require(a.stickyEnable.contains(0) == eligible, label + " eligibility");
        const auto issues = partition::verifyShape(g, schedule, shape, 1, &local);
        if (!issues.empty()) throw std::runtime_error(label + " " + issues.front());
        if (!eligible) continue;
        const auto index = [&](ValueId v) {
            return std::size_t(std::ranges::find(shape.boundaryValues, v) - shape.boundaryValues.begin());
        };
        const auto& cut = a.stickyEnable.at(0);
        require(cut.size() == (test == Case::Or || test == Case::MultiRun ? 2 : 1) &&
                std::ranges::binary_search(cut, index(f.enable)) &&
                (cut.size() == 1 || std::ranges::binary_search(cut, index(other))) &&
                a.valueMasks(index(f.enable)).front().mask == (accumulator ? (UINT64_C(1) << 34) - 2 : 2) &&
                a.valueMasks(index(f.data)).front().mask == 1 &&
                a.stateMasks(0).front().readers == (test == Case::Silent ? 0 : 1) && a.stateMasks(0).front().writers == 2,
                label + " did not isolate the sparse cut and preserve the peer");
        const auto reject = [&](auto corrupt) {
            auto bad = shape;
            corrupt(bad);
            require(!partition::verifyShape(g, schedule, bad, 1, &local).empty(), "Corrupt sticky plan verified");
        };
        if (test == Case::And) {
            reject([&](auto& bad) {
                auto& guard = bad.nodePrologues[0];
                guard.insert(guard.find(") {"), " && (" + shape.boundarySlots[index(f.data)] + " != 0)");
            });
        }
        if (accumulator) {
            require(a.stateChanged(0, 1).empty() == (test == Case::Silent),
                    "Only feedback without an external reader may omit publication");
            continue;
        }
        if (test != Case::Direct) {
            if (test != Case::Mask)
                require(shape.nodePrologues[0].starts_with("if (") &&
                        shape.nodePrologues[0].find("Sync::orByte(active_[0], 2U);") != std::string::npos,
                        label + " requires reactivation outside the original write guards");
            continue;
        }
        require(shape.privateWrites.contains(0) && shape.nodeEpilogues[0].ends_with("Sync::orByte(active_[0], 2U);\n") &&
                shape.nodePrologues[0].find("if (") == std::string::npos, "Reuse the single guard");
        for (const auto& fallback : {build(false, false, false, false, 64), build(true, true, false, false, 64),
                                     build(true, false, true, false, 64), build(true, false, false, true, 64)})
            require(fallback.activity.stickyEnable.empty() && fallback.activity.stateMasks(0).front().readers == 3 &&
                    fallback.activity.valueMasks(index(f.data)).front().mask == 3, "Restore all normal wake sources");
        reject([&](auto& bad) { bad.activity.stickyEnable.at(0) = {index(f.data)}; });
        reject([&](auto& bad) { bad.activity.values[index(f.enable)].words.clear(); });
        reject([&](auto& bad) { bad.activity.values[index(f.data)].words.front().mask |= 2; });
        reject([](auto& bad) { bad.activity.stateWords.front().readers |= 2; });
        reject([](auto& bad) { bad.activity.stateWords.front().writers = 0; });
        reject([](auto& bad) { bad.initializeBytes.front() = "active_.fill(0);"; });
        reject([](auto& bad) { bad.activity.dynamicCounts = true; });
        reject([](auto& bad) { bad.nodeGates[0] = "true"; });
        reject([](auto& bad) { bad.privateWrites.at(0).index = "bad_index"; });
        reject([](auto& bad) { bad.privateWrites.at(0).flushBeforeClose = 0; });
        reject([](auto& bad) {
            for (auto& statement : bad.nodes[0])
                if (statement.code.starts_with("if (")) statement.code.insert(4, "false && ");
        });
        reject([](auto& bad) { bad.nodeEpilogues[0].clear(); });
        reject([](auto& bad) { bad.nodeEpilogues[0] += "again = true;\n"; });
    }
}

void testStickySplit()
{
    if (detail::firrtlProvenanceEnabled()) return;
    EventFixture f;
    auto& g = f.graph;
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.compute = {0};
    schedule.states.push_back({g.findOperation("reg"), {0}, {0}, {}});
    auto& sink = schedule.nodes.emplace_back();
    sink.snEvent = partition::Event{EventKind::Gate, {f.clk}};
    const auto old = f.read("self", "reg");
    sink.members.push_back(old);
    const auto other = f.input("other");
    const std::array data{f.value(old), f.data, f.input("d2"), f.input("d3")};
    // Short write runs exceed the 512 cell-select limit after lowering,
    // even though the initial member count fits the operation budget.
    for (int i = 0; i < 516; ++i)
        sink.members.push_back(f.write("port_" + std::to_string(i), "reg", f.clk,
                                       (i & 4) ? other : f.enable, data[i % 4], i));
    schedule.cones = partition::classifyConesForAnalysis(g, 1, false, true);
    partition::setEventNodeLegacyFields(g, sink);
    partition::buildBoundaries(g, schedule, 1);
    const auto local = partition::buildLocalPlan(g, schedule, {}, 1);
    const auto build = [&](bool split) {
        return partition::planShape(f.design, g, schedule, 1, 64, false, &local,
                                    true, false, true, split, false, 1024, true);
    };
    const auto flat = build(false);
    const auto index = std::size_t(std::ranges::find(flat.boundaryValues, f.data) - flat.boundaryValues.begin());
    require(flat.activity.stickyEnable.contains(0) && flat.activity.valueMasks(index).empty() &&
            !flat.activity.stateMasks(0).front().readers, "Unsplit sink should omit both wake sources");
    const auto shape = build(true);
    require(shape.nodeSegments[0].ends.size() > 1 && shape.activity.stickyEnable.contains(0) &&
            shape.activity.valueMasks(index).empty() && !shape.activity.stateMasks(0).front().readers &&
            shape.nodePrologues[0].starts_with("if (") && shape.nodeEpilogues[0].ends_with("}\n") &&
            partition::verifyShape(g, schedule, shape, 1, &local).empty(),
            "The wake guard must enclose all segments and their publications");
}

void testStickyImmediateTask()
{
    if (detail::firrtlProvenanceEnabled()) return;
    EventFixture f;
    auto& g = f.graph;
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.compute = {0};
    schedule.states.push_back({g.findOperation("reg"), {0}, {}, {}});
    auto& sink = schedule.nodes.emplace_back();
    sink.snEvent = partition::Event{EventKind::Gate, {f.clk}};
    auto reset = f.invert("ready", f.input("reset"));
    auto enable = f.add(grh::op::bitAnd, "enabled", {f.enable, f.value(reset)});
    auto payload = f.read("payload", "reg");
    sink.members = {reset, enable, payload};
    for (unsigned i = 0; i < 12; ++i) {
        payload = f.add(grh::op::bitXor, "arg" + std::to_string(i), {f.value(payload), f.data});
        sink.members.push_back(payload);
    }
    const auto task = f.task("check", "error", f.clk, payload, true);
    g.replaceOperand(task, 1, f.value(enable));
    sink.members.push_back(task);
    schedule.cones = partition::classifyConesForAnalysis(g, 1, false, true);
    partition::setEventNodeLegacyFields(g, sink);
    partition::buildBoundaries(g, schedule, 1);
    for (std::size_t limit : {64, 3}) {
        auto shape = partition::planShape(f.design, g, schedule, 1, 64, false, nullptr, true,
                                          false, true, true, false, limit, true);
        const auto& a = shape.activity;
        const auto index = std::size_t(std::ranges::find(shape.boundaryValues, f.enable) - shape.boundaryValues.begin());
        require(a.stickyEnable.contains(0) && a.stickyEnable.at(0) == std::vector<std::size_t>{index} &&
                !a.stateMasks(0).size() && a.nodePublications[0].reactivateSites.empty() &&
                shape.nodePrologues[0] == "if ((" + shape.boundarySlots[index] + " != 0)) {\n" + a.rearm(0) &&
                shape.nodeSegments[0].ends.empty() == (limit == 64), "Task must rearm even when reset suppresses the call");
        const auto issues = partition::verifyShape(g, schedule, shape, 1);
        if (!issues.empty()) throw std::runtime_error("Task guard " + issues.front());
        shape.nodePrologues[0].clear();
        require(!partition::verifyShape(g, schedule, shape, 1).empty(), "Missing task rearm was accepted");
    }
}

void testLargePrivateTask()
{
    if (detail::firrtlProvenanceEnabled()) return;
    EventFixture f;
    auto& g = f.graph;
    const auto first = f.read("first", "reg");
    const auto task = f.task("show", "write", f.clk, first, true);
    // A shared input and a distinct port at every leaf exercise both reader
    // count changes during incremental contraction of a large task.
    for (unsigned i = 0; i < 640; ++i) {
        const auto suffix = std::to_string(i);
        const auto arg = f.add(grh::op::bitXor, "arg" + suffix, {f.data, f.input("in" + suffix)});
        g.addOperand(task, f.value(arg));
    }
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.exactWakeSources = true;
    schedule.capacity = 64;
    schedule.eventContract = true;
    schedule.cones = partition::classifyCones(g, 1, false, {}, true);
    partition::coarsenGraph(g, schedule, 1);
    partition::partitionGraph(g, schedule, 1);
    const auto issues = partition::verifyScheduleEvents(g, schedule);
    require(issues.diagnostics.empty(), "Private task contraction changed the event order");
    require(schedule.compute.size() == 1 && schedule.nodes.front().members.size() == 642,
            "Private call arguments escaped the sink");
    auto shape = partition::planShape(f.design, g, schedule, 1, 64, false, nullptr, true,
                                       false, true, true, false, 128, true);
    require(shape.activity.stickyEnable.contains(0) && shape.nodeSegments[0].ends.size() > 1 &&
            partition::verifyShape(g, schedule, shape, 1).empty(), "Missing segmented task guard");
    partition::SkeletonOptions options;
    options.dispatch = emit::ComputeDispatch::GsimByte;
    options.elidePerfCounters = true;
    const auto model = partition::planSkeleton(g, schedule, std::move(shape), options, 1);
    std::size_t cold = 0;
    for (const auto& unit : model.functionGroups) {
        const auto group = std::span(model.functions).subspan(unit.first, unit.count);
        const auto isCold = group.front().cold;
        for (const auto& fn : group) {
            require(fn.cold == isCold, "Cold and hot functions share a translation unit");
            cold += fn.cold;
        }
    }
    require(cold > 1, "Cold task segments were not isolated");
}

void testFeedbackGuard()
{
    if (detail::firrtlProvenanceEnabled()) return;
    for (unsigned mode = 0; mode < 5; ++mode) {
        EventFixture f;
        auto& g = f.graph;
        f.declareRegister("other");
        const auto target = mode == 2 ? "other" : "reg";
        const auto one = f.add(grh::op::constant, "one", {});
        g.setAttr(one, "constValue", std::string("1'b1"));
        const auto reset = f.input("reset");
        const auto old = f.read("old", target);
        const auto sum = mode == 1 ? f.add(grh::op::add, "sum", {f.data, f.value(old)}) :
            f.add(mode == 3 ? grh::op::bitAnd : grh::op::add, "sum", {f.value(old), f.data});
        const auto inner = f.add(grh::op::mux, "inner", {f.enable, f.value(one), f.value(sum)});
        const auto outer = f.add(grh::op::mux, "outer", {reset, f.value(one), f.value(inner)});
        const auto write = f.write("write", "reg", f.clk, f.value(one), f.value(outer));
        partition::Schedule s;
        s.partitionMode = partition::PartitionMode::EventTwoLayer;
        s.compute = {0};
        auto& box = s.nodes.emplace_back();
        box.members = {one, old, sum, inner, outer, write};
        if (mode == 4)
            box.members.push_back(f.write("second", "reg", f.clk, f.enable, f.data, 1));
        box.snEvent = partition::Event{EventKind::Gate, {f.clk}};
        s.states.push_back({g.findOperation("reg"), {0}, {0}, {}});
        s.states.push_back({g.findOperation("other"), {}, {}, {}});
        if (mode == 2) std::swap(s.states[0].readers, s.states[1].readers);
        s.cones = partition::classifyConesForAnalysis(g, 1, false, true);
        partition::setEventNodeLegacyFields(g, box);
        partition::buildBoundaries(g, s, 1);
        auto shape = partition::planShape(f.design, g, s, 1, 64, false, nullptr, true,
                                           false, true, true, false, 3, true);
        require(shape.activity.stickyEnable.contains(0) == (mode < 2), "Incorrect accumulator hold proof");
        auto issues = partition::verifyShape(g, s, shape, 1);
        if (!issues.empty()) throw std::runtime_error("Feedback guard " + issues.front());
        if (mode > 1) continue;
        const auto cut = shape.activity.stickyEnable.at(0);
        require(cut.size() == 3 && shape.activity.stateMasks(0).front().readers == 0,
                "Missing select or delta in feedback guard");
        for (const auto control : cut) {
            auto corrupt = shape;
            std::erase(corrupt.activity.stickyEnable.at(0), control);
            require(!partition::verifyShape(g, s, corrupt, 1).empty(), "Incomplete accumulator cut verified");
        }
    }
}

void testTaskArgumentIsolation()
{
    for (unsigned mode = 0; mode < 4; ++mode) {
        EventFixture f;
        auto& g = f.graph;
        const auto old = f.read("old", "reg");
        const auto sum = f.add(grh::op::add, "sum", {f.value(old), f.data});
        const auto write = f.write("write", f.clk, sum);
        const auto call = f.task("observe", mode == 1 ? "strobe" : "write", f.clk, sum, true);
        if (mode == 2) g.bindOutputPort("visible", f.value(sum));
        partition::Schedule s;
        s.partitionMode = partition::PartitionMode::EventTwoLayer;
        s.boundaryCost = 16;
        s.cones = partition::classifyCones(g, 1, false, {}, true);
        partition::coarsenGraph(g, s, 1);
        partition::splitEventWriteData(g, s, mode == 3 ? 0.0 : 1.0, 1, false);
        require(g.opOperands(write)[2] == f.value(sum), "Hot writer must retain its original value");
        const auto argument = g.opOperands(call)[2];
        require((argument != f.value(sum)) == (mode == 0), "Task isolation eligibility");
        if (mode) continue;
        const auto copy = g.valueDef(argument);
        const auto load = g.valueDef(g.opOperands(copy)[0]);
        require(s.copies.size() == 2 && g.opKind(copy) == grh::op::add && load != old &&
                g.opKind(load) == grh::op::registerReadPort &&
                partition::stateDeclaration(g, load) == partition::stateDeclaration(g, old),
                "Task must read the same pre-commit state privately");
        partition::partitionGraph(g, s, 1);
        const auto issues = partition::verifyScheduleEvents(g, s);
        require(issues.diagnostics.empty(), "Task copy must retain its event and reader ordering");
    }
}

void testStickyDecoderCut()
{
    EventFixture f;
    auto& g = f.graph;
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.nodes.resize(3);
    schedule.compute = {0, 1, 2};
    for (auto& node : schedule.nodes) node.snEvent = partition::Event{EventKind::Gate, {f.clk}};
    const auto address = f.input("address");
    const LogicalType type{ValueType::Logic, 3, false, LogicDomain::TwoState, {}};
    g.setValueLogicalType(address, type);
    auto& family = schedule.decodeFamilies.emplace_back(partition::DecodeFamily{address, {}});
    schedule.nodes[0].decodeFamilies = {0};
    for (unsigned i = 0; i < partition::minDecodeRows; ++i) {
        const auto suffix = std::to_string(i);
        const auto literal = f.add(grh::op::constant, "key" + suffix, {});
        g.setValueLogicalType(f.value(literal), type);
        g.setAttr(literal, "constValue", "3'd" + suffix);
        const auto row = f.add(grh::op::eq, "row" + suffix, {address, f.value(literal)});
        schedule.nodes[0].members.push_back(row);
        family.rows.push_back({i, row, f.value(row)});
        schedule.nodes[1].members.push_back(f.invert("peer" + suffix, f.value(row)));
    }
    const auto select = family.rows[5].result;
    const auto both = f.add(grh::op::logicAnd, "both", {f.enable, select});
    auto& sink = schedule.nodes[2];
    sink.members = {both, f.write("write", "reg", f.clk, f.value(both), f.data)};
    schedule.states.push_back({g.findOperation("reg"), {}, {2}, {}});
    schedule.cones = partition::classifyConesForAnalysis(g, 1, false, true);
    partition::buildBoundaries(g, schedule, 1);
    partition::Boundaries boundaries;
    for (std::size_t i = 0; i < schedule.boundaries.size(); ++i)
        boundaries.emplace(schedule.boundaries[i].value, i);
    const auto plan = [&] { return partition::shape_detail::planStickyEnables(g, schedule, boundaries); };
    const auto row = boundaries.at(select);
    require(schedule.boundaries[row].consumers.size() == 2 &&
            schedule.boundaries[boundaries.at(f.enable)].consumers.size() == 1 &&
            plan().at(2) == std::vector{row}, "Prefer a decoder row to a lower-fanout bank enable");
    const auto last = family.rows.back();
    family.rows.pop_back();
    require(plan().empty(), "A short family cannot relax the minimum suppressed source count");
    family.rows.push_back(last);
    for (const auto kind : {sim::op::systemFunction, grh::op::systemFunction}) {
        const auto name = kind == sim::op::systemFunction ? "sim_fn" : "grh_fn";
        const auto call = f.add(kind, name, {f.data});
        g.setAttr(call, "name", std::string("onehot"));
        g.setAttr(call, "effect", std::string("pure"));
        sink.members.push_back(call);
        require(plan().empty(), "Even pure system functions must disable sticky activation");
        sink.members.pop_back();
    }
    const auto unguarded = f.add(sim::op::registerWritePort, "unguarded", {f.value(f.clk), f.data}, false);
    sink.members.push_back(unguarded);
    require(plan().empty(), "Reject a write without an enable operand");
}

void testStickyWriteRanges(bool openEnd)
{
    if (detail::firrtlProvenanceEnabled()) return;
    EventFixture f;
    auto& g = f.graph;
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.compute = {0};
    schedule.states.push_back({g.findOperation("reg"), {}, {0}, {}});
    auto& sink = schedule.nodes.emplace_back();
    sink.snEvent = partition::Event{EventKind::Gate, {f.clk}};
    const LogicalType type{ValueType::Logic, 3, false, LogicDomain::TwoState, {}};
    const auto address = f.input("address");
    g.setValueLogicalType(address, type);
    const auto add = [&](OperationKind kind, const std::string& name, std::initializer_list<ValueId> args) {
        const auto op = f.add(kind, name, args);
        sink.members.push_back(op);
        return f.value(op);
    };
    std::vector<ValueId> bounds, enables;
    for (unsigned i = 0; i < 4; ++i) {
        const auto text = std::to_string(i + 1);
        const auto value = add(grh::op::constant, "bound_" + text, {});
        g.setValueLogicalType(value, type);
        g.setAttr(g.valueDef(value), "constValue", "3'd" + text);
        bounds.push_back(value);
    }
    for (unsigned i = 0; i < 3; ++i) {
        const auto suffix = std::to_string(i);
        const auto lo = add(grh::op::ge, "lo_" + suffix, {address, bounds[i]});
        const auto match = openEnd && i == 2 ? lo :
            add(grh::op::bitAnd, "match_" + suffix, {lo, add(grh::op::lt, "hi_" + suffix, {address, bounds[i + 1]})});
        enables.push_back(add(grh::op::bitAnd, "wen_" + suffix, {match, f.enable}));
    }
    enables.push_back(f.input("clear"));
    for (unsigned i = 0; i < enables.size(); ++i) {
        const auto suffix = std::to_string(i);
        sink.members.push_back(f.write("write_" + suffix, "reg", f.clk, enables[i], f.input("d" + suffix), i));
    }
    schedule.cones = partition::classifyConesForAnalysis(g, 1, false, true);
    partition::setEventNodeLegacyFields(g, sink);
    partition::buildBoundaries(g, schedule, 1);
    const auto local = partition::buildLocalPlan(g, schedule, {}, 1);
    const auto build = [&](bool bytes) {
        return partition::planShape(f.design, g, schedule, 1, 64, false, &local, true, false, true,
                                    true, false, 64, bytes);
    };
    const auto sticky = build(true);
    if (openEnd) {
        require(sticky.activity.stickyEnable.contains(0) && sticky.stickyWrites.contains(0) &&
                sticky.stickyWrites.at(0).controls.size() == 2 && sticky.stickyWrites.at(0).index.empty() &&
                partition::verifyShape(g, schedule, sticky, 1, &local).empty(),
                "Open intervals need checked controls, without a dispatch filter");
        auto corrupt = sticky;
        corrupt.stickyWrites.at(0).controls.front().high ^= true;
        require(!partition::verifyShape(g, schedule, corrupt, 1, &local).empty(), "Accepted reversed control");
        return;
    }
    const auto ordinary = build(false);
    require(!ordinary.privateWrites.at(0).index.empty(), "The control case must support a write range filter");
    require(sticky.activity.stickyEnable.contains(0) && !sticky.privateWrites.contains(0) &&
            sticky.stickyWrites.contains(0) && sticky.stickyWrites.at(0).first == 1 &&
            sticky.stickyWrites.at(0).end == 4 && sticky.stickyWrites.at(0).controls.size() == 2 &&
            sticky.nodePrologues[0].find("Sync::orByte(active_[0], 1U);") != std::string::npos &&
            partition::verifyShape(g, schedule, sticky, 1, &local).empty(),
            "An out-of-range index must not consume a sticky bit before it rearms");
    auto corrupt = sticky;
    ++corrupt.stickyWrites.at(0).first;
    require(!partition::verifyShape(g, schedule, corrupt, 1, &local).empty(), "Accepted a narrowed write interval");
}

void testStickyArrayReaders()
{
    EventFixture f;
    auto& g = f.graph;
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.nodes.resize(3);
    schedule.compute = {0, 1, 2};
    for (auto& node : schedule.nodes) node.snEvent = partition::Event{EventKind::Gate, {f.clk}};
    const auto bank = f.add(grh::op::registerDecl, "bank", {}, false);
    grh::setStateLogicalType(g, bank, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    schedule.states.push_back({bank, {1, 2}, {0}, {}});
    const auto index = [&](unsigned node, bool bit) {
        const auto op = f.add(grh::op::constant, "idx_" + std::to_string(node) + std::to_string(bit), {});
        g.setAttr(op, "constValue", std::string(bit ? "1'h1" : "1'h0"));
        schedule.nodes[node].members.push_back(op);
        return f.value(op);
    };
    const auto read = [&](unsigned node, std::string_view name, ValueId address) {
        const auto op = f.add(grh::op::registerReadArrayPort, name, {address});
        g.setAttr(op, "regSymbol", std::string("bank"));
        schedule.nodes[node].members.push_back(op);
        return f.value(op);
    };
    const auto left = f.add(sim::op::registerWriteArrayMaskPort, "left",
                            {f.value(f.clk), f.enable, index(0, false), f.data, f.input("mask")}, false);
    const auto right = f.add(sim::op::registerWriteArrayPort, "right",
                             {f.value(f.clk), f.enable, index(0, true), f.input("right_data")}, false);
    for (auto op : {left, right}) {
        g.setAttr(op, "regSymbol", std::string("bank"));
        g.setAttr(op, "writerOrder", int64_t{op == right});
        schedule.nodes[0].members.push_back(op);
    }
    const auto fixed = read(1, "fixed", index(1, false));
    const auto dynamic = read(1, "dynamic", f.input("address"));
    read(2, "peer", index(2, true));
    const auto combined = f.add(grh::op::bitXor, "combined", {fixed, dynamic});
    schedule.nodes[1].members.push_back(combined);
    schedule.nodes[1].members.push_back(f.write("save", "reg", f.clk, f.enable, f.value(combined)));
    schedule.states.push_back({g.findOperation("reg"), {}, {1}, {}});
    for (unsigned i = 0; i < 6; ++i) {
        const auto name = "extra" + std::to_string(i);
        const auto node = i % 2;
        f.declareRegister(name);
        schedule.nodes[node].members.push_back(f.write(name + "_w", name, f.clk, f.enable, f.input(name + "_d")));
        schedule.states.push_back({g.findOperation(name), {}, {node}, {}});
    }
    schedule.cones = partition::classifyConesForAnalysis(g, 1, false, true);
    for (auto& node : schedule.nodes) partition::setEventNodeLegacyFields(g, node);
    partition::buildBoundaries(g, schedule, 1);
    auto shape = partition::planShape(f.design, g, schedule, 1, 64, false, nullptr,
                                      true, false, true, true, false, 64, true);
    const auto issues = partition::verifyShape(g, schedule, shape, 1);
    if (!issues.empty()) throw std::runtime_error("Sticky array " + issues.front());
    if (detail::firrtlProvenanceEnabled()) return;
    auto& a = shape.activity;
    require(a.stickyEnable.size() == 2 && a.stateMasks(0).front().readers == 4 &&
            a.stateMasks(0, left).front().readers == 0 && a.stateMasks(0, left).front().writers == 1 &&
            a.stateMasks(0, right).front().readers == 4, "Filter fixed and wildcard sticky readers only");
    a.leafReaders.at(left).front().writers = 0;
    require(!partition::verifyShape(g, schedule, shape, 1).empty(), "A missing leaf writer escaped verification");
    a.leafReaders.at(left).front().writers = 1;
    a.leafReaders.at(left).front().readers |= 2;
    require(!partition::verifyShape(g, schedule, shape, 1).empty(), "A sticky leaf reader escaped verification");
}

void testLeafTable()
{
    EventFixture f;
    auto& graph = f.graph;
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.nodes.resize(577);
    for (std::size_t i = 0; i < schedule.nodes.size(); ++i) {
        schedule.compute.push_back(i);
        schedule.nodes[i].snEvent = partition::Event{EventKind::Gate, {f.clk}};
    }
    const auto bank = f.add(grh::op::registerDecl, "bank", {}, false);
    grh::setStateLogicalType(graph, bank, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    schedule.states.push_back({bank, {}, {0}, {}});
    const auto zero = f.add(grh::op::constant, "zero", {});
    const auto one = f.add(grh::op::constant, "one", {});
    graph.setAttr(zero, "constValue", std::string("1'h0"));
    graph.setAttr(one, "constValue", std::string("1'h1"));
    const auto address = f.input("address");
    const auto reader = [&](std::size_t node, ValueId index) {
        const auto op = f.add(grh::op::registerReadArrayPort, "read_" + std::to_string(node), {index});
        graph.setAttr(op, "regSymbol", std::string("bank"));
        schedule.nodes[node].members.push_back(op);
        schedule.states.front().readers.push_back(node);
    };
    for (unsigned i = 1; i <= 9; ++i) {
        reader(i * 64, address);
        reader(i, f.value(one));
    }
    reader(0, f.value(zero));
    for (unsigned i = 10; i < 17; ++i) reader(i, f.value(zero));
    const auto write = [&](unsigned order, ValueId index) {
        const auto op = f.add(sim::op::registerWriteArrayPort, "store_" + std::to_string(order),
                              {f.value(f.clk), f.enable, index, f.data}, false);
        graph.setAttr(op, "regSymbol", std::string("bank"));
        graph.setAttr(op, "writerOrder", int64_t{order});
        schedule.nodes[0].members.push_back(op);
        return op;
    };
    const auto left = write(0, f.value(zero));
    const auto right = write(1, f.value(one));
    const auto repeated = write(2, f.value(zero));
    const auto unknown = write(3, address);
    const auto plan = partition::buildActivityPlan(graph, schedule, 1);
    const auto table = partition::skeleton_detail::planStateActivityTable(plan, 16);
    require(table && table->entries.size() == 60 && plan.leafTables.size() == 2 &&
            plan.leafTableOffsets.at(left) == plan.leafTableOffsets.at(repeated) &&
            plan.leafTableOffsets.at(right) != plan.leafTableOffsets.at(left) &&
            !plan.leafReaders.contains(unknown), "Missing shared, distinct or wildcard leaf row");
    const auto l = plan.leafTableOffsets.at(left);
    const auto r = plan.leafTableOffsets.at(right);
    require(table->entries[l + 1] == 0x1fc01 && table->entries[r + 1] == 0x3ff &&
            table->entries[l + 19] == 1 && table->entries[r + 19] == 1,
            "Table must keep wildcard readers and competing writers");
    require(plan.stateChanged(0, 0, {}, {}, left).find("activateState(20, 40,") != std::string::npos &&
            plan.stateChanged(0, 0, {}, {}, right).find("activateState(40, 60,") != std::string::npos &&
            partition::skeleton_detail::planStateTableChange(plan, 0, 0, left).keepMask == UINT64_MAX &&
            partition::skeleton_detail::planStateTableChange(plan, 0, 0, right).keepMask == UINT64_MAX - 1,
            "Per-write self-read exclusion was lost");
}

void testShortRowPublications()
{
    EventFixture f;
    auto& g = f.graph;
    const LogicalType row{ValueType::Logic, 48, false, LogicDomain::TwoState, {6}};
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.nodes.resize(2);
    schedule.compute = {0, 1};
    schedule.nodes[0].snEvent = partition::Event{EventKind::Gate, {f.clk}};
    schedule.nodes[1].snEvent = partition::Event{EventKind::Top, {}};
    for (unsigned i = 0; i < 2; ++i) {
        const auto name = "row_" + std::to_string(i);
        const auto reg = f.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(g, reg, row);
        const auto data = f.input("in_" + name);
        g.setValueLogicalType(data, row);
        schedule.nodes[0].members.push_back(f.write("write_" + name, name, f.clk, f.enable, data));
        const auto read = f.read("read_" + name, name);
        g.setValueLogicalType(f.value(read), row);
        schedule.nodes[1].members.push_back(read);
        schedule.states.push_back({reg, {1}, {0}, {}});
    }
    schedule.cones = partition::classifyConesForAnalysis(g, 1, false, true);
    for (auto& node : schedule.nodes) partition::setEventNodeLegacyFields(g, node);
    partition::buildBoundaries(g, schedule, 1);
    auto shape = partition::planShape(f.design, g, schedule, 1, 64, false, nullptr,
                                      true, false, true, true, false, 64, true);
    require(partition::verifyShape(g, schedule, shape, 1).empty(), "Invalid row publication");
    auto& code = shape.nodes[0].front().code;
    const auto copy = code.find("std::memmove(destination, source, 6)");
    require(copy != code.npos && code.find("std::memcmp(destination, source, 6)") < copy &&
            code.find("change_mask", copy) != code.npos, "Expected compare, copy and aggregate: " + code);
    code[code.find('6', copy)] = '5';
    require(!partition::verifyShape(g, schedule, shape, 1).empty(), "Accepted truncated row publication");
}

void testShortWriteRuns()
{
    for (const int count : {2, 3, 4, 5}) {
        EventFixture f;
        const auto data = f.invert("payload", f.data);
        OperationId last;
        for (int i = 0; i < count; ++i)
            last = f.write("port_" + std::to_string(i), "reg", f.clk, f.enable, i ? f.data : f.value(data), i);
        const auto schedule = runEventTwoLayerPartition(f);
        const auto node = ownerOf(schedule, last);
        const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
        for (const auto limit : {1, 64}) {
            const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local,
                                                     true, false, true, true, false, limit);
            require(partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(),
                    "Invalid short write run");
            std::string code;
            for (const auto& part : shape.nodes[node]) code += part.code;
            if (count <= 4) {
                require(countText(code, " ? grh_val : ") == count &&
                        countText(code, "grh_write_enabled_") == count + 1 &&
                        shape.nodeSegments[node].callGuards.empty(),
                        "Sample once across each short run, including segment boundaries: " + code);
            } else {
                require(code.find(" ? grh_val : ") == code.npos, "Keep longer shared guards intact");
            }
        }
    }

    EventFixture f;
    const auto write = f.write("wide", "reg", f.clk, f.enable, f.data);
    emit::ActivityPlan activity;
    activity.eventTwoLayer = true;
    activity.perfCounters = false;
    activity.topWordMask = {3};
    activity.states.push_back({0, 1});
    activity.stateWords.push_back({0, 1, 1});
    const auto eligible = [&](int width) {
        return partition::useBranchlessCommitWrite(f.graph, write,
            {ValueType::Logic, width, false, LogicDomain::TwoState, {}}, activity, 0, 0, false);
    };
    require(eligible(31) && !eligible(32) && !eligible(64), "Keep idle wide counter stores guarded");
    activity.stateWords[0].readers |= 2;
    require(eligible(32) && eligible(64) && !eligible(65), "External scalar readers allow masked commits");
}

void testWriteSegments()
{
    for (const auto& [producers, writes] : {std::pair{4, 6}, std::pair{24, 4}, std::pair{24, 20}}) {
        EventFixture f;
        auto data = f.data;
        for (int i = 0; i < producers; ++i)
            data = f.value(f.invert("private_" + std::to_string(i), data));
        OperationId last;
        for (int i = 0; i < writes; ++i) {
            last = f.write("port_" + std::to_string(i), "reg", f.clk, f.enable,
                           i ? f.data : data, i);
            f.graph.setAttr(last, simplify::writeGroupAttr, int64_t{3});
        }
        const auto schedule = runEventTwoLayerPartition(f);
        const auto id = ownerOf(schedule, last);
        const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
        const auto build = [&](std::size_t limit) {
            return partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local,
                                        true, false, true, true, false, limit);
        };
        const auto flat = build(writes);
        require(flat.nodeSegments[id].ends.empty(), "Deferred producers must not force segmentation");
        const auto shape = build(3);
        require(partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(), "Invalid write segments");
        const auto& segments = shape.nodeSegments[id];
        require(!segments.ends.empty() && !segments.callGuards.empty(), "Expected sampled segment guards");
        std::size_t begin = 0;
        for (auto end : segments.ends) {
            std::size_t emitted = 0;
            for (; begin < end; ++begin) {
                // Storage rendering can prepend local declarations to a deferred placeholder.
                std::string_view code = shape.nodes[id][begin].code;
                if (const auto decl = code.rfind("{};\n"); decl != code.npos) code.remove_prefix(decl + 4);
                emitted += code.find_first_not_of(" \t\r\n") != code.npos;
            }
            require(emitted > 0 && emitted <= 3, "Segment limit must count only emitted statements");
        }
        require(segments.callGuards.front().empty() &&
                segments.callGuards.at(1).starts_with("frame.grh_write_enabled_"),
                "A guarded leaf must be called only after sampling the enable");
        if (producers + writes < 16) {
            std::string first;
            for (std::size_t i = 0; i < segments.ends.front(); ++i) first += shape.nodes[id][i].code;
            require(countText(first, "if (frame.grh_write_enabled_") == 1 &&
                    first.find(") {{") != std::string::npos,
                    "A partial segment must share one enable while preserving inner scopes");
        }
    }
}

void testEventMuxLowering()
{
    for (const auto width : {8, 65}) {
        EventFixture f;
        const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
        const auto arm = [&](std::string_view name) {
            const auto value = f.graph.createValue(f.graph.internSymbol(name), type);
            f.graph.bindInputPort(name, value);
            return value;
        };
        const auto mux = f.add(grh::op::mux, "select", {f.data, arm("yes"), arm("no")}, false);
        f.graph.addResult(mux, f.graph.createTemporaryValue(type));
        f.task("display", "$display", f.clk, mux, true);
        SessionStore session;
        buildScheduleForPlan(f.design, session, partition::PartitionMode::EventTwoLayer);
        const auto& schedule = prepareVerifiedSchedule(f.design, session);
        const auto& shape = requireSessionValue<transform::event_staged::SessionPlan>(
            &session, transform::event_staged::planSessionKey(f.graph)).shape.value();
        const auto& code = activityStatement(shape.nodes.at(ownerOf(schedule, mux)), mux);
        require(countText(code, " ? ") == 1 && countText(code, " != 0") == 1 &&
                countText(code, "__builtin_unpredictable(") == (width <= 64 ? 1u : 0u),
                "Only a narrow leaf mux should hint its single condition: " + code);
    }
}

void testBoundedWideLoadCaches()
{
    for (const auto width : {65, 72, 128, 129}) {
        for (const bool oversized : {false, true}) {
            if (oversized && width != 128) continue;
            Fixture f;
            const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState};
            const auto input = f.input("payload");
            f.graph.setValueLogicalType(input, type);
            const auto producer = f.add(grh::op::bitNot, "invert", {input});
            const auto boundary = f.value(producer);
            f.graph.setValueLogicalType(boundary, type);
            const auto packed = f.add(grh::op::concat, "packed", {input, input});
            f.graph.setValueLogicalType(f.value(packed),
                {ValueType::Logic, width * 2, false, LogicDomain::TwoState});
            partition::Schedule schedule;
            schedule.nodes.resize(2);
            schedule.nodes[0].members = {producer, packed};
            schedule.boundaries = {{boundary, 0, {1}}, {f.value(packed), 0, {1}}};
            for (int i : {0, 1}) {
                const auto suffix = std::to_string(i);
                const auto use = f.add(i ? grh::op::bitXor : grh::op::bitOr, "use" + suffix, {input, boundary});
                f.graph.setValueLogicalType(f.value(use), type);
                const auto view = f.add(grh::op::assign, "view" + suffix, {f.value(packed)});
                f.graph.setValueLogicalType(f.value(view),
                    {ValueType::Logic, width * 2, false, LogicDomain::TwoState, {2}});
                schedule.nodes[1].members.push_back(use);
                schedule.nodes[1].members.push_back(view);
            }
            if (oversized) {
                for (std::size_t i = 0; i < 1021; ++i) {
                    const auto filler = f.add(grh::op::constant, "padding" + std::to_string(i), {});
                    f.graph.setAttr(filler, "constValue", std::string("1'h0"));
                    schedule.nodes[1].members.push_back(filler);
                }
            }
            const auto plan = partition::buildLocalPlan(f.graph, schedule, {.dead = false}, 2);
            const auto& loads = plan.nodes[1].loads;
            const bool shouldCache = width <= 128 && !oversized;
            if (shouldCache) {
                require(loads.size() == 2 && loads[0].value == input && loads[1].value == boundary,
                        "Eligible 65..128-bit scalars should cache, excluding element-backed values");
            } else {
                require(loads.empty(), "A scalar above 128 bits or in a node above 1024 members was cached");
            }
        }
    }
}

void testZeroInitializerElision()
{
    Fixture f;
    auto& graph = f.graph;
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    const auto logicType = [](int32_t width, std::vector<int64_t> shape = {}) {
        return LogicalType{ValueType::Logic, width, false, LogicDomain::TwoState, std::move(shape)};
    };
    const auto state = [&](std::string_view name, LogicalType type, grh::InitSpec initializers) {
        const auto operation = graph.createOperation(grh::op::registerDecl, graph.internSymbol(name));
        grh::setStateLogicalType(graph, operation, std::move(type));
        grh::setStateInitSpec(graph, operation, initializers);
        schedule.states.push_back({operation});
        return operation;
    };

    const auto zeroScalar = state("zero_scalar", logicType(8),
        {{grh::InitKind::Constant, "8'h00"}});
    const auto zeroArray = state("zero_array", logicType(16, {2}),
        {{grh::InitKind::Fill, "8'h00"}});
    grh::InitStep nonzero{grh::InitKind::Fill, "8'h5a"};
    grh::InitStep partialZero{grh::InitKind::Fill, "8'h00"};
    partialZero.start = 1;
    partialZero.count = 1;
    const auto overlay = state("overlay", logicType(32, {4}), {nonzero, partialZero});
    grh::InitStep random{grh::InitKind::Random};
    random.seed = 53;
    grh::InitStep zeroAfterRandom{grh::InitKind::Fill, "8'h00"};
    zeroAfterRandom.start = 0;
    zeroAfterRandom.count = 1;
    const auto randomOverlay = state("random_overlay", logicType(16, {2}),
        {random, zeroAfterRandom});
    grh::InitStep readmem{grh::InitKind::Readmem};
    readmem.file = "unused.hex";
    readmem.format = "hex";
    const auto readmemOverlay = state("readmem_overlay", logicType(16, {2}),
        {readmem, zeroAfterRandom});
    const auto cache = state("cache", logicType(67108864, {131072}),
        {{grh::InitKind::Constant, "67108864'bx"}});
    const auto cleared = state("cleared", logicType(67108864, {131072}),
        {random, {grh::InitKind::Constant, "67108864'b0"}});

    const auto shape = partition::planShape(f.design, graph, schedule, 1, 64, false);
    require(std::ranges::none_of(shape.initialize, [&](const auto& statement) {
                return statement.operation == zeroScalar || statement.operation == zeroArray;
            }), "Leading zero Constant and Fill records should be elided after parse validation");
    const auto statementsFor = [&](OperationId operation) {
        return std::ranges::count(shape.initialize, operation, &emit::Statement::operation);
    };
    require(statementsFor(cache) == 0 && statementsFor(cleared) == 2,
            "Oversized two-state arrays must honor initializer order without packing the whole memory");
    require(statementsFor(overlay) == 2 && statementsFor(randomOverlay) == 2 &&
            statementsFor(readmemOverlay) == 2,
            "A nonzero, Random, or Readmem record must preserve following partial zero writes");
    if (detail::firrtlProvenanceEnabled()) {
        const auto scalarPoolClear = std::ranges::find_if(shape.initialize, [](const auto& statement) {
            return statement.code.starts_with("grh_state_0.fill({});");
        });
        require(scalarPoolClear != shape.initialize.end() &&
                std::ranges::find(scalarPoolClear->provenanceOperations, zeroScalar) !=
                    scalarPoolClear->provenanceOperations.end(),
                "The scalar pool clear must retain the elided state provenance");
        const auto arrayPoolClear = std::ranges::find_if(shape.initialize, [](const auto& statement) {
            return statement.code.starts_with("grh_state_1.fill({});");
        });
        require(arrayPoolClear != shape.initialize.end() &&
                std::ranges::find(arrayPoolClear->provenanceOperations, zeroArray) !=
                    arrayPoolClear->provenanceOperations.end() &&
                std::ranges::find(arrayPoolClear->provenanceOperations, readmemOverlay) !=
                    arrayPoolClear->provenanceOperations.end(),
                "The shared array pool clear must retain every elided declaration source");
    }

    Fixture invalid;
    const auto invalidState = invalid.graph.createOperation(grh::op::registerDecl,
        invalid.graph.internSymbol("invalid_range"));
    grh::setStateLogicalType(invalid.graph, invalidState, logicType(16, {2}));
    grh::setStateInitSpec(invalid.graph, invalidState, {{grh::InitKind::Fill, "8'h00"}});
    invalid.graph.setAttr(invalidState, "initSpecStarts", std::vector<int64_t>{3});
    partition::Schedule invalidSchedule;
    invalidSchedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    invalidSchedule.states.push_back({invalidState});
    bool rejected = false;
    try {
        (void)partition::planShape(invalid.design, invalid.graph, invalidSchedule, 1, 64, false);
    } catch (const std::invalid_argument& error) {
        rejected = std::string_view(error.what()) == "Initializer start is outside the state";
    }
    require(rejected, "Zero elision must preserve InitSpec range validation and diagnostics");
}

void testBitIntWidths()
{
    enum class Scope { Top, FixedPoint, Unrelated };
    const auto required = [](OperationKind kind, int32_t width, bool sign, Scope scope = Scope::Top) {
        Fixture f;
        auto& graph = scope == Scope::Top ? f.graph : f.design.createGraph("body");
        const LogicalType type{ValueType::Logic, width, sign, LogicDomain::TwoState, {}};
        const auto input = [&](Graph& target, const char* name) {
            const auto value = target.createValue(target.internSymbol(name), type);
            target.bindInputPort(name, value);
            return value;
        };
        const auto op = graph.createOperation(kind, graph.internSymbol("wide"));
        const auto result = graph.createTemporaryValue(type);
        graph.addResult(op, result);
        if (scope == Scope::FixedPoint) {
            graph.setMetadata(simplify::fixedPointBodyMetadata, true);
            graph.addOperand(op, result);
            graph.addOperand(op, input(graph, "in0"));
            graph.bindOutputPort("out0", result);
            const auto fixed = f.add(simplify::fixedPoint, "fixed", {input(f.graph, "rhs")}, false);
            f.graph.setAttr(fixed, "bodyGraph", graph.symbol());
            f.graph.addResult(fixed, f.graph.createTemporaryValue(type));
            const auto error = simplify::verifyFixedPoint(f.graph, fixed);
            require(error.empty(), error);
        } else {
            graph.addOperand(op, input(graph, "lhs"));
            graph.addOperand(op, input(graph, "rhs"));
            if (scope == Scope::Unrelated) f.input("bit");
        }
        partition::Schedule schedule;
        schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
        return partition::planShape(f.design, f.graph, schedule, 1).maxNativeWidth;
    };
    constexpr auto limit = emit::nativeWidthLimit;
    require(required(grh::op::bitXor, limit + 1, false) == limit + 64,
            "The public width guard must cover the aligned port above the arithmetic limit");
    require(required(grh::op::div, limit, true) == limit + 1 &&
            required(grh::op::mod, 128, true, Scope::FixedPoint) == 129 &&
            required(grh::op::div, 128, false) == 128,
            "Signed division and remainder need an extra bit, including in fixed-point bodies");
    for (const auto kind : {grh::op::mul, grh::op::div, grh::op::mod}) {
        require(required(kind, limit + 1, false, Scope::Unrelated) == 0,
                "Unrelated graphs must not constrain the selected top");
        for (const auto scope : {Scope::Top, Scope::FixedPoint}) {
            bool rejected = false;
            try {
                (void)required(kind, limit + 1, false, scope);
            } catch (const std::invalid_argument& error) {
                rejected = std::string_view(error.what()).find("exceeds the arithmetic limit") != std::string_view::npos;
            }
            require(rejected, "Oversized multiplication and division must fail before invoking Clang");
        }
    }
}

void testWideConcat()
{
    EventFixture f;
    const auto input = f.input("wide");
    f.graph.setValueLogicalType(input, {ValueType::Logic, 95, false, LogicDomain::TwoState, {}});
    const auto zero = f.add(grh::op::constant, "padding", {});
    f.graph.setValueLogicalType(f.value(zero), {ValueType::Logic, 512, false, LogicDomain::TwoState, {}});
    f.graph.setAttr(zero, "constValue", std::string("512'h0"));
    const auto op = f.add(grh::op::concat, "packed", {f.value(zero), input, f.enable});
    f.graph.setValueLogicalType(f.value(op), {ValueType::Logic, 608, false, LogicDomain::TwoState, {8}});
    f.task("observe", "$display", f.clk, op, true);
    const auto schedule = runEventTwoLayerPartition(f);
    const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
    const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local);
    const auto code = activityStatement(shape.nodes.at(ownerOf(schedule, op)), op);
    require(code.find("std::array<unsigned _BitInt(76), 8>") != std::string::npos &&
            code.find("copyBits") == std::string::npos && countText(code, "] |= static_cast<unsigned _BitInt(76)>") == 3 &&
            code.find(" >> 75") != std::string::npos, "Expected three nonzero native pieces: " + code);
}

void testRepeatedLeaves()
{
    for (auto kind : {grh::op::concat, grh::op::arrayCreate}) {
        EventFixture f;
        const auto a = f.input("first"), b = f.input("middle"), c = f.input("last");
        const auto op = f.add(kind, "packed", {a, a, a, a, a, a, a, a, b, c, c, c, c, c, c, c, c, c});
        const LogicalType type{ValueType::Logic, 18, false, LogicDomain::TwoState, {18}};
        f.graph.setValueLogicalType(f.value(op), type);
        f.task("observe", "$display", f.clk, op, true);
        const auto schedule = runEventTwoLayerPartition(f);
        const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
        const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local);
        const auto code = activityStatement(shape.nodes.at(ownerOf(schedule, op)), op);
        const bool reverse = kind == grh::op::concat;
        require(countText(code, "std::fill_n(") == 2 &&
                code.find(reverse ? ".data() + 0, 9, " : ".data() + 0, 8, ") != code.npos &&
                code.find(reverse ? "[9] = " : "[8] = ") != code.npos &&
                code.find(reverse ? ".data() + 10, 8, " : ".data() + 9, 9, ") != code.npos,
                "Mixed array runs must follow the operand order and retain the singleton: " + code);
    }
}

void testScalarExpressions()
{
    for (int width : {2, 7, 16, 31, 32, 33, 63, 64}) {
        EventFixture f;
        const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
        const auto data = f.input("payload");
        f.graph.setValueLogicalType(data, type);
        const auto literal = [&](std::string_view name, std::uint64_t bits) {
            const auto op = f.add(grh::op::constant, name, {});
            f.graph.setValueLogicalType(f.value(op), type);
            f.graph.setAttr(op, "constValue", std::to_string(width) + "'d" + std::to_string(bits));
            return f.value(op);
        };
        const auto zero = literal("zero", 0);
        const auto ones = literal("ones", UINT64_MAX >> (64 - width));
        const auto high = literal("high", std::uint64_t{1} << (width - 1));
        const auto observe = [&](OperationId op, int bits) {
            f.graph.setValueLogicalType(f.value(op), {ValueType::Logic, bits, false, LogicDomain::TwoState, {}});
            f.task("show_" + std::to_string(op.index), "$display", f.clk, op, true);
            return op;
        };
        const auto mux = [&](std::string_view name, ValueId yes, ValueId no) {
            return observe(f.add(grh::op::mux, name, {f.enable, yes, no}), width);
        };
        const auto pos = mux("pos", data, zero), neg = mux("neg", zero, data);
        const auto set = mux("set", ones, data), clear = mux("clear", data, ones);
        const auto shift = mux("shift", high, zero), flip = mux("flip", zero, high);
        const auto both = mux("both", ones, zero);
        const auto quotient = observe(f.add(grh::op::div, "quotient", {data, high}), width);
        const auto remainder = observe(f.add(grh::op::mod, "remainder", {data, high}), width);
        const auto under = observe(f.add(grh::op::lt, "under", {data, zero}), 1);
        const auto above = observe(f.add(grh::op::ge, "above", {data, zero}), 1);
        const auto upper = observe(f.add(grh::op::lt, "upper", {data, high}), 1);
        const auto repeat = observe(f.add(grh::op::replicate, "repeat", {f.enable}), width);
        f.graph.setAttr(repeat, "rep", int64_t{width});
        const auto product = observe(f.add(grh::op::replicate, "product", {data}), 2 * width);
        f.graph.setAttr(product, "rep", int64_t{2});
        const auto concat = observe(f.add(grh::op::concat, "concat", {f.data, f.enable, f.enable, f.data}), 4);
        const auto schedule = runEventTwoLayerPartition(f);
        const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
        const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local);
        const auto code = [&](OperationId op) { return activityStatement(shape.nodes.at(ownerOf(schedule, op)), op); };
        const auto bound = [&](OperationId op) {
            const auto id = ownerOf(schedule, op);
            const auto& members = schedule.nodes[id].members;
            return local.nodes[id].members.at(std::ranges::find(members, op) - members.begin()).expressionWidth;
        };
        const auto carrier = width <= 32 ? "static_cast<std::uint32_t>" : "static_cast<std::uint64_t>";
        require(code(under).find("0U") != std::string::npos && code(under).find(" < ") == std::string::npos &&
                code(above).find("1U") != std::string::npos && code(above).find(" >= ") == std::string::npos &&
                code(upper).find(" < ") != std::string::npos,
                "Frozen graphs must elide unsigned lower bounds and keep data-dependent upper bounds");
        require(code(quotient).find("grh_runtime::udivFast(") != std::string::npos &&
                code(remainder).find("grh_runtime::umodFast(") != std::string::npos,
                "Unsigned scalar division and remainder must use the runtime fast paths");
        require(bound(pos) == width && bound(neg) == width && bound(shift) == width &&
                bound(set) == (width == 64 ? 64 : -1) && bound(clear) == bound(set),
                "Constant-arm select bounds must cover the entire unnormalized expression");
        require(code(pos).find("(0 - " + std::string(carrier)) != std::string::npos &&
                code(neg).find(" - 1) & ") != std::string::npos &&
                code(set).find(") | ") != std::string::npos && code(clear).find(" - 1) | ") != std::string::npos &&
                code(shift).find(" << " + std::to_string(width - 1)) != std::string::npos &&
                code(flip).find("(!") != std::string::npos && code(both).find(" ^ ((0 - ") != std::string::npos,
                "Expected unsigned masks and single-bit select shifts");
        require(code(repeat).find("(0 - ") != std::string::npos &&
                (width > 32 || code(product).find(" * ") != std::string::npos) &&
                code(concat).find("grh_c_assembly_") == std::string::npos &&
                countText(code(concat), "(0 - ") == 1, "Expected scalar repeats and a single folded bit run");
    }
}

void testForwardByteTableRanges()
{
    emit::ActivityPlan plan;
    plan.eventTwoLayer = plan.preciseRoundContinuation = plan.gsimByteDispatch = true;
    plan.slots.resize(20 * emit::activityWordBits);
    plan.valueFallbacks.resize(2);
    for (std::size_t word = 1; word < 18; word += 2) {
        plan.valueFallbacks[0].words.push_back({word, 2, 0});
        plan.valueFallbacks[1].words.push_back({word, 5, word <= 9 ? 1U : 0U});
    }
    plan.valueFallbacks[1].backward = true;
    const auto at = [&](std::size_t word) { return plan.valueTableChanged(0, word * emit::activityWordBits); };
    const auto full = "activateValue(0, 0, 9);\n";
    require(plan.valueTableChanged(0) == full && at(0) == full && at(8) == full && at(19) == full,
            "An absent publisher word must leave the full forward row intact");
    const auto first = at(1), middle = at(9), last = at(17);
    require(first.ends_with("activateValue(0, 1, 9);\n") && countText(first, "activateValue(") == 1 &&
            last.ends_with("activateValue(0, 0, 8);\n") && countText(last, "activateValue(") == 1 &&
            middle.ends_with("activateValue(0, 0, 4);\nactivateValue(0, 5, 9);\n") &&
            countText(middle, "pendingByte |=") == 1 && countText(middle, "Sync::orByte(active_[72],") == 1 &&
            middle.find("eligibleByte") != std::string::npos && plan.valueTableChanged(0) == full,
            "Each publisher must handle its own byte once and skip only its word in the shared row");
    const auto backward = plan.valueTableChanged(1, 9 * emit::activityWordBits + 1);
    require(backward.find("again |= Sync::orBackwardByte(") != std::string::npos &&
            backward.ends_with("again |= activateBackwardValue(1, 9);\n"),
            "Backward rows must retain local continuation and the checked table loop");
    emit::Skeleton model;
    model.fileStem = "ranges";
    emit::skeleton_detail::addActivity(model, plan, {}, 3);
    const auto fn = std::ranges::find(model.functions, "activateValue", &emit::ModelFunction::name);
    require(fn != model.functions.end() && fn->parameters == "std::size_t value, std::size_t first, std::size_t last",
            "Missing forward range helper");
    std::string body;
    for (const auto& line : fn->statements) body += line.code;
    require(body.find("base + 2 * first") != std::string::npos && body.find("base + 2 * last") != std::string::npos &&
            body.find("activateWord(word,") != std::string::npos && body.find("publisherWord") == std::string::npos &&
            body.find("changedMask") == std::string::npos, "The forward loop must apply unmasked word pairs");
    plan.dynamicCounts = true;
    require(at(1) == "activateValue(0, ~std::uint64_t{0}, 64, &pendingByte, eligibleByte);\n",
            "Counted byte dispatch must retain the snapshot arguments");
    plan.gsimByteDispatch = plan.dynamicCounts = false;
    require(at(1) == "activateValue(0, ~std::uint64_t{0});\n",
            "Word dispatch must retain its original change mask");
}

void testActivityTableShards()
{
    using namespace partition::skeleton_detail;
    const auto limit = activityTableShardSize({});
    require(limit == 1048576, "Unexpected activity table floor");
    emit::ActivityPlan plan;
    plan.valueFallbacks.resize(2);
    plan.valueFallbacks.front().words.push_back({0, 1, 0});
    const auto direct = planValueActivityTables(plan, limit);
    const auto sharded = planValueActivityTables(plan, 2);
    require(direct.values && sharded.values &&
            direct.values->offsets.lookup == ActivityTable::Lookup::Direct &&
            sharded.values->offsets.lookup == ActivityTable::Lookup::Sharded &&
            sharded.values->entries.lookup == ActivityTable::Lookup::Direct &&
            direct.values->offsets.entries == sharded.values->offsets.entries,
            "Only tables exceeding the shard budget should require indirection");
    emit::Skeleton model;
    model.fileStem = "reader";
    emit::skeleton_detail::addActivity(model, plan, {}, 2);
    require(std::ranges::find(model.privateMembers, "static std::size_t value_readers_entry(std::size_t index) "
                              "{ return reader_value_readers_entry_data_0[index]; }") != model.privateMembers.end() &&
            std::ranges::find(model.functions, "value_readers_entry", &emit::ModelFunction::name) == model.functions.end() &&
            std::ranges::find(model.functions, "value_readers_offset", &emit::ModelFunction::name) != model.functions.end(),
            "Single-shard lookups must be inline while multi-shard indexing stays out of line");

    plan.parallel = plan.gsimByteDispatch = plan.eventTwoLayer = true;
    plan.slots.resize(64);
    plan.topWordMask.resize(1);
    plan.taskBytes.resize(9);
    for (std::size_t index = 0; index < 8; ++index) plan.taskBytes[index] = {63 + index, 0, 255};
    plan.taskBytes[0] = {0, 0, 255};
    plan.taskBytes[1] = {1, 8, 7};
    plan.taskBytes[8] = {64, 0, 248};
    plan.valueFallbacks.front().words.front().mask = 0x8a00;
    plan.states.push_back({0, 1, 0});
    plan.stateWords.push_back({0, 0x8200, 0x0800});
    plan.stateTableEntries = 2;
    const auto clustered = [&](std::size_t budget) {
        emit::Skeleton result;
        result.fileStem = "cluster";
        result.simThreads = 4;
        result.cacheGroups = 2;
        emit::skeleton_detail::addActivity(result, plan, {}, budget);
        return result;
    };
    const auto packed = clustered(limit);
    const auto entries = [&](const std::string& name) {
        const auto found = std::ranges::find(packed.tables, "cluster_" + name + "_data_0", &emit::ModelTable::name);
        require(found != packed.tables.end(), "Missing physical mask table");
        return found->entries;
    };
    require(entries("value_readers_start") == std::vector<std::size_t>{0, 2} &&
            entries("value_readers_target") == std::vector<std::size_t>{0x102, 0x4088} &&
            entries("state_activity_target") == std::vector<std::size_t>{0x100000102ULL, 0x100004088ULL},
            "Physical masks must keep the logical state byte and split each target by task");
    plan.valueFallbacks.front().words.front().mask |= 1;
    const auto expanded = clustered(2);
    require(std::ranges::find(expanded.tables, "cluster_value_readers_entry_data_0",
                              &emit::ModelTable::name) != expanded.tables.end(),
            "Physical expansion beyond a shard must retain the original table");
}

void testReaderSignals()
{
    EventFixture fixture;
    constexpr std::size_t words = 34, slots = words * 64;
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.simThreads = 4;
    schedule.cacheGroups = 2;
    schedule.nodes.resize(slots);
    auto& plan = schedule.mtasks.emplace();
    plan.simThreads = 4;
    plan.tasks = {{.id = 0, .slotCount = 64},
                  {.id = 1, .thread = 1, .slotBegin = 64, .slotCount = 128},
                  {.id = 2, .thread = 2, .slotBegin = 192, .slotCount = slots - 192}};

    emit::Shape shape;
    shape.className = "GrhSIM_Signals";
    shape.fileStem = "grhsim_Signals";
    shape.nodes.resize(slots);
    shape.nodeSegments.resize(slots);
    shape.nodePrologues.resize(slots);
    shape.nodeEpilogues.resize(slots);
    shape.nodeDispatchStatements.resize(slots, 1);
    auto& activity = shape.activity;
    activity.eventTwoLayer = activity.gsimByteDispatch = activity.parallel = true;
    activity.perfCounters = activity.activityWordRegisters = false;
    activity.topWordMask.resize(words);
    activity.nodePublications.resize(slots);
    activity.orderedByte.resize(slots / 8);
    for (const auto& task : plan.tasks) {
        for (std::size_t slot = task.slotBegin; slot < task.slotBegin + task.slotCount; ++slot) {
            schedule.compute.push_back(slot);
            activity.slots.push_back(slot);
            activity.taskEnd.push_back(task.slotBegin + task.slotCount);
            if (slot % 8 == 0) activity.taskBytes.push_back({slot / 8, 0, 255});
            shape.nodeGates.emplace_back("(pulse != 0)");
            shape.nodes[slot].push_back({{}, "again |= true;\n"});
        }
    }
    for (std::size_t row = 0; row < 3; ++row) {
        auto& table = activity.valueFallbacks.emplace_back();
        for (std::size_t word = 2; word < words; ++word)
            table.words.push_back({word, word + 1 == words ? 1ULL << row : 1ULL, 0});
        for (unsigned copy = 0; copy < 2; ++copy) {
            const auto producer = (row == 2 ? copy : row) * 64;
            auto& boundary = schedule.boundaries.emplace_back();
            boundary.producer = producer;
            for (const auto& word : table.words)
                boundary.consumers.push_back(word.word * 64 + std::countr_zero(word.mask));
            activity.values.emplace_back().fallback = row;
        }
    }
    partition::SkeletonOptions options;
    options.maxFunctionOps = 8;
    options.gsimByteBatchBudget = 1;
    options.dispatch = emit::ComputeDispatch::GsimByte;
    options.elidePerfCounters = true;
    const auto model = partition::planSkeleton(fixture.graph, schedule, std::move(shape), options, 1);
    const auto code = [&](std::string_view name) {
        const auto function = std::ranges::find(model.functions, name, &emit::ModelFunction::name);
        require(function != model.functions.end(), "Missing multi-task notification path");
        std::string result;
        for (const auto& line : function->statements) result += line.code;
        return result;
    };
    const auto publish = code("activateValue");
    require(publish.find("if (grh_pull_ && first == 0)") != publish.npos &&
            publish.find("Sync::orByte(active_[16], 1);") != publish.npos &&
            publish.find("grh_signal_2") == publish.npos,
            "Only complete rows with one publisher task can replace remote notifications");
    const auto consumer = code("p_compute_event_fast_task_2");
    require(consumer.find("if (grh_signal_0 | grh_signal_1) active_[24] |= 1;") != consumer.npos &&
            code("p_compute_event_fast_task_0").find("grh_signal_0 = false;") != consumer.npos,
            "Reset each signal before publication and merge matching targets at the reader");
}

void testBytePulseDispatch()
{
    EventFixture f;
    for (std::size_t batches : {4, 8, 260}) {
        partition::Schedule schedule;
        schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
        const auto count = batches * 64;
        schedule.nodes.resize(count);
        emit::Shape shape;
        shape.className = "GrhSIM_Pulses";
        shape.fileStem = "grhsim_Pulses";
        shape.activity.eventTwoLayer = shape.activity.gsimByteDispatch = true;
        shape.activity.perfCounters = shape.activity.activityWordRegisters = false;
        shape.activity.topWordMask.resize(batches);
        shape.activity.nodePublications.resize(count);
        shape.nodes.resize(count);
        shape.nodeSegments.resize(count);
        shape.nodePrologues.resize(count);
        shape.nodeEpilogues.resize(count);
        shape.nodeDispatchStatements.resize(count, 1);
        for (std::size_t i = 0; i < count; ++i) {
            schedule.compute.push_back(i);
            shape.activity.slots.push_back(i);
            shape.nodeGates.emplace_back(batches == 4 ? "(p != 0) || (q != 0) || (r != 0) || (s != 0)" :
                i < 128 ? "(q != 0)" :
                i < 192 ? "(p != 0) || (q != 0)" : "(p != 0)");
            shape.nodes[i].push_back({{}, "again |= true;\n"});
        }
        partition::SkeletonOptions options;
        options.maxFunctionOps = 8;
        options.dispatch = emit::ComputeDispatch::GsimByte;
        options.elidePerfCounters = true;
        const auto model = partition::planSkeleton(f.graph, schedule, std::move(shape), options, 1);
        std::string root, fast, slow;
        for (const auto& function : model.functions) {
            if (!function.name.starts_with("p_compute_event")) continue;
            std::string code;
            for (const auto& line : function.statements) code += line.code;
            require(countText(code, "p_compute_batch_") <= 256, "Oversized event dispatcher");
            if (function.name == "p_compute_event") root = code;
            else if (function.name.starts_with("p_compute_event_fast")) fast += code;
            else slow += code;
        }
        if (batches == 4) {
            require(countText(root, " = grh_pulse(") == 4 && countText(root, " : : \"memory\"") == 1 &&
                    root.find("if (grh_clause(grh_p0) || grh_clause(grh_p1) || grh_clause(grh_p2) || "
                              "grh_clause(grh_p3))") != root.npos,
                    "Separate pulse loads and constrain each term of a four-way gate");
        } else if (batches == 8) {
            require(countText(root, "const bool grh_p") == 2 && countText(root, "(p != 0)") == 1 &&
                    countText(root, "p_compute_batch_") == batches && fast.empty() && slow.empty(),
                    "Small dispatchers must cache without splitting");
        } else {
            require(root.find("(p != 0) ? p_compute_event_fast() : p_compute_event_slow()") != root.npos &&
                    fast.find("p_compute_event_fast_1();") != fast.npos &&
                    countText(fast, "p_compute_batch_") == batches && countText(slow, "p_compute_batch_") == 3 &&
                    countText(slow, "p_compute_batch_0_2(") == 1 && countText(slow, "(q != 0)") == 1 &&
                    countText(fast, "(q != 0)") == 1 && (fast + slow).find("(p != 0)") == root.npos,
                    "Cofactoring must preserve mixed gates and omit only false batches");
        }
    }
}

void testSingleCellGuards()
{
    for (const int depth : {0, 4, 5}) {
        EventFixture f;
        auto data = f.data;
        for (int i = 0; i < depth; ++i)
            data = f.value(f.add(grh::op::bitXor, "producer" + std::to_string(i), {data, f.enable}));
        const auto write = f.write("store", "reg", f.clk, f.enable, data);
        const auto schedule = runEventTwoLayerPartition(f);
        const auto id = ownerOf(schedule, write);
        const auto shape = partition::planShape(f.design, f.graph, schedule, 1);
        const auto& code = activityStatement(shape.nodes[id], write);
        require((code.find("__builtin_unpredictable(grh_en)") != code.npos) == (depth <= 4) &&
                code.starts_with(depth <= 4 ? "{\n" : "if (") &&
                partition::verifyShape(f.graph, schedule, shape, 1).empty(), "Bad producer guard " + code);
    }
    {
        EventFixture f;
        const LogicalType word{ValueType::Logic, 64, false, LogicDomain::TwoState, {}};
        grh::setStateLogicalType(f.graph, f.graph.findOperation("reg"), word);
        const auto old = f.read("count", "reg");
        f.graph.setValueLogicalType(f.value(old), word);
        const auto next = f.invert("next_count", f.value(old));
        f.graph.setValueLogicalType(f.value(next), word);
        const auto write = f.write("write_count", f.clk, next);
        const auto schedule = runEventTwoLayerPartition(f);
        const auto shape = partition::planShape(f.design, f.graph, schedule, 1);
        require(activityStatement(shape.nodes.at(ownerOf(schedule, write)), write).starts_with("if ("),
                "A gated self-only counter must skip the idle store");
    }
    EventFixture f;
    auto& graph = f.graph;
    const auto bank = f.add(grh::op::registerDecl, "bank", {}, false);
    grh::setStateLogicalType(graph, bank, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto one = f.add(grh::op::constant, "one", {});
    graph.setAttr(one, "constValue", std::string("1'b1"));
    const auto store = [&](int64_t order, ValueId enable) {
        const auto op = f.add(sim::op::registerWriteArrayMaskPort, "store" + std::to_string(order),
                              {f.value(f.clk), enable, f.value(one), f.data, f.input("mask" + std::to_string(order))}, false);
        graph.setAttr(op, "regSymbol", std::string("bank"));
        graph.setAttr(op, "writerOrder", order);
        return op;
    };
    const auto first = store(0, f.enable);
    const auto second = store(1, f.input("other"));
    const auto schedule = runEventTwoLayerPartition(f);
    const auto id = ownerOf(schedule, first);
    for (const auto limit : {1, 8}) {
        const auto shape = partition::planShape(f.design, graph, schedule, 1, 64, false, nullptr,
                                                 true, false, true, true, false, limit);
        const auto& body = shape.nodes[id];
        const auto& code = activityStatement(body, first);
        require(code.find(" & static_cast<bool>(") != code.npos && code.find(" && ") == code.npos &&
                code.find("[1];") != code.npos && countText(code, "auto& cell = ") == 1 &&
                countText(code, "auto grh_cur = cell;") == (limit == 1 ? 0 : 1) &&
                countText(code, "__builtin_unpredictable(grh_en)") == (limit == 1 ? 1 : 2) &&
                partition::verifyShape(graph, schedule, shape, 1).empty(), "Invalid cell chain " + code);
        if (limit > 1)
            require(std::ranges::find(body, first, &emit::Statement::operation)->additionalOperations ==
                    std::vector{second} && countText(code, "grh_cur & ~") == 2, "Lost masked write priority");
    }
}

void testUnsignedWriteBounds()
{
    for (const bool port : {false, true}) {
        for (const int width : {1, 2}) {
            EventFixture f;
            const LogicalType coord{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
            const LogicalType type{ValueType::Logic, 2, false, LogicDomain::TwoState, {2}};
            const auto input = f.graph.createValue(f.graph.internSymbol("axis"), coord);
            f.graph.bindInputPort("axis", input);
            auto index = input;
            if (!port) {
                const auto op = f.add(grh::op::bitNot, "internal", {input}, false);
                index = f.graph.createTemporaryValue(coord);
                f.graph.addResult(op, index);
            }
            grh::setStateLogicalType(f.graph, f.add(grh::op::registerDecl, "bank", {}, false), type);
            const auto write = f.add(sim::op::registerWriteArrayPort, "write",
                {f.value(f.clk), f.enable, index, f.data}, false);
            f.graph.setAttr(write, "regSymbol", std::string("bank"));
            f.graph.setAttr(write, "writerOrder", int64_t{0});
            const auto read = f.add(grh::op::registerReadArrayPort, "sample", {index});
            f.graph.setAttr(read, "regSymbol", std::string("bank"));
            f.write("consumer", "reg", f.rst, f.enable, f.value(read));
            const auto base = f.graph.createValue(f.graph.internSymbol("base"), type);
            f.graph.bindInputPort("base", base);
            const auto one = f.add(grh::op::constant, "one", {});
            f.graph.setAttr(one, "constValue", std::string("1'b1"));
            const std::array update{grh::CombArrayUpdateEntry{f.enable, std::span(&index, 1), f.data}};
            const auto updated = grh::createCombArrayUpdate(f.graph, base, update);
            const auto patch = f.graph.valueDef(updated);
            f.graph.bindOutputPort("result", updated);
            const auto schedule = runEventTwoLayerPartition(f);
            const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
            const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local);
            require(partition::verifyShape(f.graph, schedule, shape, 1, &local).empty(), "Invalid index plan");
            for (const auto op : {write, patch}) {
                std::string code;
                const auto collect = [&](const auto& statements) {
                    for (const auto& line : statements)
                        if (line.operation == op) code += line.code;
                };
                for (const auto& node : shape.nodes) collect(node);
                collect(shape.output);
                require(!code.empty() && (code.find(" < 2)") != code.npos) == (port || width > 1) &&
                        code.find("true &&") == code.npos, "Unexpected dynamic write bound: " + code);
                const bool checked = port || width > 1;
                require(code.find(op == write ? "__builtin_unpredictable(grh_en)" : "__builtin_unpredictable(grh_ok)") != code.npos &&
                        code.find(" && ") == code.npos && (code.find(" & static_cast<bool>") != code.npos) == checked &&
                        (code.find(": std::size_t{0}") != code.npos) == checked, "Bad guarded address " + code);
                if (op == write)
                    require(code.find("next != cell") != code.npos && code.find("if (next !=") == code.npos &&
                            code.find("change_mask & ") != code.npos && code.find("grh_active_mask_") == code.npos,
                            "A single leaf must notify its only Compute reader directly: " + code);
            }
        }
    }
}

void testEventArrayWriteAddress()
{
    EventFixture f;
    auto& graph = f.graph;
    const LogicalType coordinate{ValueType::Logic, 3, false, LogicDomain::TwoState, {}};
    const LogicalType rowType{ValueType::Logic, 2, false, LogicDomain::TwoState, {2}};
    const auto input = [&](std::string_view name, const LogicalType& type) {
        const auto value = graph.createValue(graph.internSymbol(name), type);
        graph.bindInputPort(name, value);
        return value;
    };
    const auto constant = [&](std::string_view name, std::string literal) {
        const auto op = f.add(grh::op::constant, name, {}, false);
        graph.setAttr(op, "constValue", std::move(literal));
        graph.addResult(op, graph.createTemporaryValue(coordinate));
        return f.value(op);
    };
    const auto fixed = constant("two", "3'd2");
    const auto alias = f.add(grh::op::assign, "two_alias", {fixed}, false);
    graph.addResult(alias, graph.createTemporaryValue(coordinate));
    const auto outside = constant("five", "3'd5");
    const auto index = input("index", coordinate);
    const auto row = input("row", rowType);
    const auto mask = input("mask", rowType);
    const auto write = [&](std::string name, OperationKind kind, std::initializer_list<ValueId> args) {
        const auto declaration = f.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(graph, declaration, {ValueType::Logic, 30, false, LogicDomain::TwoState, {3, 5, 2}});
        const auto op = f.add(kind, "write_" + name, args, false);
        graph.setAttr(op, "regSymbol", name);
        graph.setAttr(op, "writerOrder", int64_t{0});
        return op;
    };
    const auto fire = f.value(f.clk);
    const auto fixedRow = write("fixed", sim::op::registerWriteArrayPort, {fire, f.enable, f.value(alias), fixed, row});
    const auto mixedRow = write("mixed", sim::op::registerWriteArrayMaskPort, {fire, f.enable, fixed, index, row, mask});
    const auto dynamicRow = write("dynamic", sim::op::registerWriteArrayPort, {fire, f.enable, index, index, row});
    const auto invalidRow = write("invalid", sim::op::registerWriteArrayPort, {fire, f.enable, index, outside, row});

    SessionStore session;
    buildScheduleForPlan(f.design, session, partition::PartitionMode::EventTwoLayer);
    prepareVerifiedSchedule(f.design, session);
    const auto& shape = requireSessionValue<transform::event_staged::SessionPlan>(
        &session, transform::event_staged::planSessionKey(graph)).shape.value();
    const auto body = [&](OperationId op) -> const std::string& {
        for (const auto* groups : {&shape.nodes, &shape.nba})
            for (const auto& statements : *groups) {
                const auto found = std::ranges::find(statements, op, &emit::Statement::operation);
                if (found != statements.end()) return found->code;
            }
        throw std::runtime_error("Missing array write body");
    };
    const auto& fixedCode = body(fixedRow);
    require(fixedCode.find(".data() + (24);") != std::string::npos && fixedCode.find(" != 0)") != std::string::npos &&
            fixedCode.find("grh_runtime::updateBytes<2>(destination, source)") != std::string::npos &&
            fixedCode.find("std::mem") == std::string::npos &&
            fixedCode.find(" < 3)") == std::string::npos && fixedCode.find(" < 5)") == std::string::npos,
            "A bulk write must compare and copy exactly two leaves from row (2,2) under its enable");
    const auto& mixedCode = body(mixedRow);
    require(mixedCode.find(" < 3)") == std::string::npos && mixedCode.find(" < 5)") != std::string::npos &&
            mixedCode.find(" * 2 + 20;") != std::string::npos && mixedCode.find("grh_runtime::any(") != std::string::npos,
            "A mixed masked write must keep the dynamic column bound, leaf stride and mask guard");
    for (const auto op : {dynamicRow, invalidRow})
        require(body(op).find(" < 3)") != std::string::npos && body(op).find(" < 5)") != std::string::npos,
                "Dynamic and out-of-range coordinates must retain their runtime bounds");
}

std::uint64_t activityLiteral(std::string_view code, std::string_view marker)
{
    const auto found = code.find(marker);
    require(found != std::string_view::npos, "Missing activity update " + std::string(marker) + " in " + std::string(code));
    auto literal = code.substr(found + marker.size());
    const bool hex = literal.starts_with("0x");
    if (hex)
        literal.remove_prefix(2);
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(literal.data(), literal.data() + literal.size(), value, hex ? 16 : 10);
    require(error == std::errc{} && std::string_view(end, literal.data() + literal.size()).starts_with("ULL"),
            "Missing constant activity mask in " + std::string(code));
    return value;
}

void requireChangedStateGuard(std::string_view code, std::string_view update)
{
    const auto check = code.find("if (next != ");
    const auto notify = code.find(update);
    require(check != std::string_view::npos && notify != std::string_view::npos && check < notify &&
            notify < code.find("\n}", check), "State activity update escaped its change check: " + std::string(code));
}

void testEventActivityPlanRoundTrip()
{
    EventFixture f;
    auto& g = f.graph;
    constexpr std::size_t wordBits = emit::activityWordBits;
    constexpr std::size_t publisher = emit::inlineActivityWords * wordBits + 1;
    constexpr std::size_t nearConsumer = publisher + 1;
    constexpr std::size_t farConsumer = nearConsumer + wordBits;
    constexpr std::size_t lastConsumer = nearConsumer + emit::inlineActivityWords * wordBits;
    const auto word = [](std::size_t slot) { return slot / wordBits; };
    const auto bit = [](std::size_t slot) { return std::uint64_t{1} << (slot % wordBits); };
    const auto writerOnlyData = f.input("writer_only_data");
    const auto publishData = f.input("publish_data");
    const auto highData = f.input("shared_state_data");
    f.declareRegister("writer_only");
    f.declareRegister("many_readers");
    f.declareRegister("commit_a");
    f.declareRegister("commit_b");

    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    schedule.capacity = 1;
    schedule.states = {{g.findOperation("reg"), {}, {}, {}},
                       {g.findOperation("writer_only"), {}, {}, {}},
                       {g.findOperation("many_readers"), {}, {}, {}},
                       {g.findOperation("commit_a"), {}, {}, {}},
                       {g.findOperation("commit_b"), {}, {}, {}}};
    const auto appendBox = [&](std::vector<OperationId> members, bool edge = true) {
        schedule.compute.push_back(schedule.nodes.size());
        auto& node = schedule.nodes.emplace_back();
        node.members = std::move(members);
        node.snEvent = edge ? partition::Event{EventKind::Gate, {f.clk}} : partition::Event{EventKind::Top, {}};
        partition::setEventNodeLegacyFields(g, node);
    };
    const auto task = [&](const std::string& name, std::span<const ValueId> values, bool edge = true,
                          std::string_view proc = "always", std::string_view kind = "$display") {
        const auto op = f.add(sim::op::systemTask, name, {f.value(f.clk), f.enable}, false);
        for (const auto value : values)
            g.addOperand(op, value);
        g.setAttr(op, "name", std::string(kind));
        g.setAttr(op, "procKind", std::string(proc));
        g.setAttr(op, "eventDriven", edge);
        g.setAttr(op, "hasTiming", edge);
        return op;
    };
    const auto imported = f.add(grh::op::dpicImport, "activity_foreign", {}, false);
    g.setAttr(imported, "argsName", std::vector<std::string>{});
    g.setAttr(imported, "argsDirection", std::vector<std::string>{});
    g.setAttr(imported, "argsWidth", std::vector<int64_t>{});
    g.setAttr(imported, "argsSigned", std::vector<bool>{});
    g.setAttr(imported, "hasReturn", true);
    g.setAttr(imported, "returnWidth", int64_t{1});
    g.setAttr(imported, "returnSigned", false);
    const auto dpi = [&](std::string_view name, bool edge, std::string_view proc) {
        const auto op = f.add(sim::op::dpicCall, name, {f.value(f.clk), f.enable});
        g.setAttr(op, "targetImportSymbol", std::string("activity_foreign"));
        g.setAttr(op, "procKind", std::string(proc));
        g.setAttr(op, "eventDriven", edge);
        g.setAttr(op, "hasTiming", edge);
        return op;
    };
    for (std::size_t slot = 0; slot < publisher; ++slot) {
        const auto label = "early_" + std::to_string(slot);
        std::vector<OperationId> members;
        std::vector<ValueId> args;
        const auto read = [&](std::size_t state, std::string_view name) {
            schedule.states[state].readers.push_back(slot);
            members.push_back(f.read(label + "_" + std::string(name), name));
            args.push_back(f.value(members.back()));
        };
        if (slot % wordBits == 0)
            read(2, "many_readers");
        if (slot == publisher - 2)
            read(0, "reg");
        if (slot == publisher - 1) {
            read(1, "writer_only");
            members.push_back(f.invert("private_task_data", args.back()));
            args.back() = f.value(members.back());
        }
        if (slot == publisher - 1 || slot == 1) {
            read(3, "commit_a");
            read(4, "commit_b");
        }
        members.push_back(task(label, args));
        appendBox(std::move(members));
    }
    const auto readSelf = f.read("read_self", "reg");
    const auto readSharedSelf = f.read("read_shared_self", "many_readers");
    const auto inlineValue = f.invert("inline_value", publishData);
    const auto pairA = f.invert("pair_a", writerOnlyData);
    const auto pairB = f.invert("pair_b", highData);
    const auto portA = f.write("a_first", "commit_a", f.clk, f.enable, f.data, 0);
    const auto lastA = f.write("a_last", "commit_a", f.clk, f.enable, highData, 1);
    const auto portB = f.write("b_first", "commit_b", f.clk, f.enable, f.data, 0);
    const auto lastB = f.write("b_last", "commit_b", f.clk, f.enable, writerOnlyData, 1);
    const auto sharedA = f.invert("shared_a", f.data);
    const auto sharedB = f.add(grh::op::bitXor, "shared_b", {f.data, f.enable});
    const auto strobeEnable = f.invert("strobe_enable", writerOnlyData);
    const ValueId selfArgs[] = {f.value(readSelf), f.value(readSharedSelf)};
    const auto edgeTask = task("edge_task", selfArgs);
    const auto edgeDpi = dpi("edge_dpi", true, "always");
    const auto inlineWrite = f.write("inline_write", "reg", f.clk, f.enable, f.data, 0);
    const auto writerOnly = f.write("writer_only_write", "writer_only", f.clk, f.enable, writerOnlyData, 0);
    const auto sharedWriteA = f.write("shared_write_a", "many_readers", f.clk, f.enable, highData, 0);
    const auto sharedWriteB = f.write("shared_write_b", "many_readers", f.clk, f.enable, f.data, 1);
    schedule.states[0].readers.push_back(publisher);
    schedule.states[2].readers.push_back(publisher);
    for (auto& state : std::span(schedule.states).first(3))
        state.writers = {publisher, nearConsumer};
    schedule.states[3].writers = schedule.states[4].writers = {publisher};
    appendBox({readSelf, readSharedSelf, inlineValue, sharedA, sharedB, strobeEnable, edgeTask, edgeDpi,
               inlineWrite, writerOnly, sharedWriteA, sharedWriteB, pairA, pairB, portA, lastA, portB, lastB});

    OperationId sharedWriteOther;
    for (std::size_t slot = nearConsumer; slot <= lastConsumer; ++slot) {
        const auto label = "late_" + std::to_string(slot);
        std::vector<ValueId> args;
        if ((slot - nearConsumer) % wordBits == 0)
            args = {f.value(sharedA), f.value(sharedB)};
        if (slot == nearConsumer || slot == farConsumer)
            args.push_back(f.value(inlineValue));
        if (slot == nearConsumer + 1) {
            args.push_back(f.value(edgeDpi));
            const auto delayed = task("delayed_display", args, true, "always", "$strobe");
            g.replaceOperand(delayed, 1, f.value(strobeEnable));
            appendBox({delayed});
            continue;
        }
        if (slot >= nearConsumer + 2 * wordBits && slot <= nearConsumer + 5 * wordBits &&
            (slot - nearConsumer) % wordBits == 0) {
            args.push_back(f.value(pairA));
            args.push_back(f.value(pairB));
        }
        std::vector<OperationId> members{task(label, args)};
        if (slot == nearConsumer) {
            members.push_back(f.write("inline_write_other", "reg", f.clk, f.enable, f.data, 1));
            members.push_back(f.write("writer_only_other", "writer_only", f.clk, f.enable, f.data, 1));
            sharedWriteOther = f.write("shared_write_other", "many_readers", f.clk, f.enable, highData, 2);
            members.push_back(sharedWriteOther);
        }
        appendBox(std::move(members));
    }
    const auto nba = f.write("shared_nba", "many_readers", f.clk, f.enable, highData, 3);
    schedule.states[2].nba = {nba};
    const auto sampleSlot = schedule.nodes.size();
    const auto sample = f.add(sim::op::systemFunction, "sample_time", {}, false);
    const auto sampleValue = g.createTemporaryValue(LogicalType{ValueType::Logic, 64, false, LogicDomain::TwoState, {}});
    g.addResult(sample, sampleValue);
    g.setAttr(sample, "name", std::string("time"));
    g.setAttr(sample, "effect", std::string("sample"));
    g.setAttr(sample, "sampleId", std::string("grhsim.sample/sample_time"));
    g.setAttr(sample, "sampleScope", std::string("eval"));
    const ValueId sampleArgs[] = {sampleValue};
    const auto plainTask = task("plain_task", sampleArgs, false, "always_comb");
    const auto initialTask = task("initial_task", sampleArgs, false, "initial");
    const auto plainDpi = dpi("plain_dpi", false, "always_comb");
    const auto initialDpi = dpi("initial_dpi", false, "initial");
    appendBox({sample, plainTask, initialTask, plainDpi, initialDpi}, false);

    schedule.cones = partition::classifyConesForAnalysis(g, 1, false, true);
    partition::coarsenGraph(g, schedule, 1);
    schedule.semanticOwners.resize(schedule.units.size(), partition::noSemanticOwner);
    const auto unit = [&](OperationId op) {
        const auto found = std::ranges::find(schedule.units, op);
        require(found != schedule.units.end(), "Missing activity fixture unit " + g.operationDisplayName(op));
        return static_cast<std::uint32_t>(found - schedule.units.begin());
    };
    for (const auto& node : schedule.nodes) {
        const auto root = unit(node.members.front());
        for (const auto op : node.members)
            schedule.semanticOwners[unit(op)] = root;
    }
    schedule.semanticOwners[unit(nba)] = unit(nba);
    partition::buildBoundaries(g, schedule, 1);

    const auto install = [&](SessionStore& session) {
        session.emplace(partition::scheduleSessionKey(g),
            std::make_unique<SessionSlotValue<partition::SessionSchedule>>(
                partition::SessionSchedule{f.design.instanceId(), g.id(), f.design.revision(), schedule}));
    };
    SessionStore memorySession;
    install(memorySession);
    runSchedulePass(f.design, memorySession, "grhsim-partition-verify-events", {"-in-memory"});
    const auto& memoryPlan = prepareVerifiedSchedule(f.design, memorySession);
    require(!g.metadata(partition::checkpointMetadata), "Activity memory route published a checkpoint");
    const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
        &memorySession, transform::event_staged::planSessionKey(g));
    const auto& shape = plan.shape.value();
    const auto& activity = shape.activity;

    const auto boundary = [&](OperationId op) {
        const auto found = std::ranges::find(memoryPlan.boundaries, f.value(op), &partition::Boundary::value);
        require(found != memoryPlan.boundaries.end(), "Missing activity fixture boundary " + g.operationDisplayName(op));
        return static_cast<std::size_t>(found - memoryPlan.boundaries.begin());
    };
    const auto inlineBoundary = boundary(inlineValue);
    const auto sharedBoundaryA = boundary(sharedA);
    const auto sharedBoundaryB = boundary(sharedB);
    const auto sameWord = word(publisher);
    const auto beforeWord = word(publisher - 2);
    const auto afterWord = word(farConsumer);
    const auto field = "grh_active_mask_" + std::to_string(publisher) + "_" + std::to_string(sameWord);
    const auto directUpdate = [](std::size_t index) { return "activateWord(" + std::to_string(index) + ", "; };
    const auto publisherBody = std::span(shape.nodes[publisher]);
    const auto& inlineWriteCode = activityStatement(publisherBody, inlineWrite);
    const auto& writerOnlyCode = activityStatement(publisherBody, writerOnly);
    const auto& inlineValueCode = activityStatement(publisherBody, inlineValue);
    const auto& prologue = shape.nodePrologues[publisher];
    const auto& epilogue = shape.nodeEpilogues[publisher];
    const auto& groups = activity.nodePublications[publisher].groups;
    require(groups.size() == 2 && groups[1].operations == std::vector{pairA, pairB} &&
            groups[0].operations == std::vector{lastA, lastB} &&
            !groups[0].allCommits && !groups[1].allCommits &&
            countText(prologue, "std::uint8_t grh_chg_") == 2 && countText(epilogue, "if (grh_chg_") == 1 &&
            epilogue.find("const auto grh_cm = ") < epilogue.find(directUpdate(sameWord)),
            "Equal scalar and commit notifications must flush once per kind before shared words");
    require(countText(prologue, "std::uint64_t " + field + " = 0;") == 1 &&
            countText(epilogue, directUpdate(sameWord) + field + ");") == 1,
            "State and value activity did not share one activity-word accumulator");
    require(inlineWriteCode.find("const auto change_mask = -static_cast<std::uint64_t>(next != grh_state_") !=
                std::string::npos && inlineWriteCode.find("if (next !=") == std::string::npos,
            "Scalar publication must mask both the accumulated word and the single-site word");
    require(writerOnlyCode.find("const auto change_mask = -static_cast<std::uint64_t>(next != grh_state_") !=
                std::string::npos && writerOnlyCode.find("if (next !=") == std::string::npos,
            "The register-only state notification must be masked");
    require(inlineValueCode.find("-static_cast<std::uint64_t>(next != " + shape.boundarySlots[inlineBoundary] + ")") !=
            std::string::npos, "Scalar boundary notification lost the value change predicate");

    const auto stateSame = activityLiteral(inlineWriteCode, field + " |= change_mask & ");
    const auto stateBefore = activityLiteral(inlineWriteCode, directUpdate(beforeWord) + "change_mask & ");
    const auto valueSame = activityLiteral(inlineValueCode, field + " |= change_mask & ");
    const auto valueAfter = activityLiteral(inlineValueCode, directUpdate(afterWord) + "change_mask & ");
    require(activityLiteral(writerOnlyCode, field + " |= change_mask & ") == (bit(publisher - 1) | bit(nearConsumer)),
            "Writer-only inline notification kept self or missed another reader/writer");
    for (const bool stateChanged : {false, true}) {
        for (const bool valueChanged : {false, true}) {
            const std::array merged{stateChanged ? stateBefore : 0,
                                    (stateChanged ? stateSame : 0) | (valueChanged ? valueSame : 0),
                                    valueChanged ? valueAfter : 0};
            const std::array expected{stateChanged ? bit(publisher - 2) : 0,
                (stateChanged ? bit(publisher) | bit(nearConsumer) : 0) | (valueChanged ? bit(nearConsumer) : 0),
                valueChanged ? bit(farConsumer) : 0};
            require(merged == expected, "Coalesced state/value activity differs at a publication point");
        }
    }

    const auto sharedRow = activity.values[sharedBoundaryA].fallback;
    require(sharedRow != partition::noNode && sharedRow == activity.values[sharedBoundaryB].fallback &&
            activity.valueMasks(sharedBoundaryA).size() == emit::inlineActivityWords + 1,
            "High-fanout values did not intern identical activity rows");
    const auto valueFlag = "grh_value_changed_" + std::to_string(sharedRow);
    const std::string stateFlag = "grh_state_changed_2";
    require(countText(prologue, "bool " + valueFlag + " = false;") == 1 &&
            countText(prologue, "bool " + stateFlag + " = false;") == 1 &&
            countText(epilogue, "if (" + valueFlag + ")") == 1 &&
            countText(epilogue, "if (" + stateFlag + ")") == 1 &&
            countText(epilogue, activity.valueTableChanged(sharedRow)) == 1 &&
            countText(epilogue, activity.stateChanged(2, publisher)) == 1,
            "Repeated shared state/value sites did not publish each table row once at box exit");
    for (const auto op : {sharedA, sharedB}) {
        const auto& code = activityStatement(publisherBody, op);
        require(code.find(valueFlag + " |= change_mask != 0;") != std::string::npos &&
                code.find("activateValue(") == std::string::npos,
                "Shared value publication escaped the actual change mask or the box epilogue");
    }
    for (const auto op : {sharedWriteA, sharedWriteB}) {
        const auto& code = activityStatement(publisherBody, op);
        require(code.find("grh_next_2 = ") != std::string::npos && code.find(stateFlag) == std::string::npos,
                "A merged port may only update the candidate");
        require(code.find("activateState(") == std::string::npos, "Shared state published before the box epilogue");
    }
    const auto commit = std::ranges::find(publisherBody, sharedWriteB, &emit::Statement::commitWrite);
    require(commit != publisherBody.end() && commit->code.starts_with("if (grh_next_2 != grh_state_") &&
            commit->code.ends_with(stateFlag + " = true;\n}\n"),
            "The final scalar change check must guard the shared publication flag");
    const auto& nearEpilogue = shape.nodeEpilogues[nearConsumer];
    const auto& nbaCode = activityStatement(shape.nba[2], nba);
    requireChangedStateGuard(activityStatement(shape.nodes[nearConsumer], sharedWriteOther), stateFlag + " = true;");
    requireChangedStateGuard(nbaCode, "activateState(");
    require(activity.states[2].tableBegin != partition::noNode &&
            activityLiteral(epilogue, ", " + std::to_string(sameWord) + ", ") == UINT64_MAX &&
            activityLiteral(nearEpilogue, ", " + std::to_string(sameWord) + ", ") == ~bit(nearConsumer) &&
            activityLiteral(nbaCode, "~std::size_t{0}, ") == UINT64_MAX,
            "Shared state writer filtering disagrees for reader-writer, writer-only or NBA");
    for (const auto& stateWord : activity.stateMasks(2)) {
        const auto readers = bit(stateWord.word * wordBits) | (stateWord.word == sameWord ? bit(publisher) : 0);
        const auto writers = stateWord.word == sameWord ? bit(publisher) | bit(nearConsumer) : 0;
        require(activity.stateMask(stateWord, publisher).mask == (readers | writers) &&
                activity.stateMask(stateWord, nearConsumer).mask == (readers | (writers & ~bit(nearConsumer))) &&
                activity.stateMask(stateWord, partition::noNode).mask == (readers | writers),
                "Shared state activity differs from the independent reader/writer sets");
    }
    for (const auto& target : activity.valueMasks(sharedBoundaryA))
        require(target.mask == bit(nearConsumer), "Shared boundary missed or added a target in its activity word");
    const auto fireBoundary = boundary(f.clk);
    const auto heldBoundary = boundary(edgeDpi);
    const auto enableBoundary = boundary(strobeEnable);
    require(!memoryPlan.boundaries[fireBoundary].consumers.empty() && activity.valueMasks(fireBoundary).empty(),
            "A fire-only operand generated a Compute activity notification");
    require(memoryPlan.boundaries[heldBoundary].output && activity.valueMasks(heldBoundary).empty(),
            "A delayed display argument generated a Compute activity notification");
    require(activity.valueMasks(enableBoundary).size() == 1 &&
            activity.valueMasks(enableBoundary).front().mask == bit(nearConsumer + 1),
            "A delayed display lost activity for its Compute enable");

    const auto assertCalls = [&](const emit::Shape& lowered) {
        const auto activation = "setActive(" + std::to_string(publisher) + ");";
        const auto fire = "(" + lowered.boundarySlots[fireBoundary] + " != 0)";
        for (const auto op : {edgeDpi, edgeTask}) {
            const auto& code = activityStatement(lowered.nodes[publisher], op);
            const auto guardEnd = code.find(" {\n");
            const auto call = code.find(op == edgeDpi ? "::activity_foreign(" : "runtime_.task(");
            const auto notify = code.find(activation);
            const auto prefix = op == edgeTask && !detail::firrtlProvenanceEnabled()
                ? "if (__builtin_expect(static_cast<bool>(" + fire + ") & " : "if (" + fire + " && ";
            require(code.starts_with(prefix) && guardEnd < call &&
                    call < notify && code.ends_with(activation + "\n}\n") &&
                    code.find("changed") == std::string::npos,
                    "Event call did not self-activate solely after executing inside the enable guard: " + code);
            if (op == edgeTask)
                require(code.find("__builtin_expect(static_cast<bool>(") < guardEnd &&
                        code.find("[[gnu::noinline, gnu::cold]]") < call && code.find("})();") < notify,
                        "Immediate task must return from its cold call before reactivation");
        }
        for (const auto op : {plainTask, initialTask, plainDpi, initialDpi}) {
            const auto& code = activityStatement(lowered.nodes[sampleSlot], op);
            require(code.find("setActive(") == std::string::npos && code.find("active_[") == std::string::npos,
                    "Non-event or initial call self-activated: " + code);
        }
    };
    assertCalls(shape);
    require(shape.nodeGates[publisher] != "true" && shape.nodeGates[sampleSlot] == "true",
            "The Shape did not retain the edge gate and Top box distinction");
    auto mismatchedGates = memoryPlan;
    // Isolate the lowering contract from Rule 1, which rules out this artificial gate mismatch in a checkpoint.
    std::swap(mismatchedGates.nodes[publisher].snEvent, mismatchedGates.nodes[sampleSlot].snEvent);
    assertCalls(partition::planShape(f.design, g, mismatchedGates, 1, 64, false, &*plan.local));
    const auto epoch = "grh_sample_" + std::to_string(sample.index);
    const auto& sampleCode = activityStatement(shape.nodes[sampleSlot], sample);
    const auto activation = "setActive(" + std::to_string(sampleSlot) + ");\n";
    require(std::ranges::count(shape.input, activation, &emit::Statement::code) == 1 &&
            sampleCode.starts_with("if (" + epoch + " != runtime_.evaluationCount()) {\n" +
                                   epoch + " = runtime_.evaluationCount();\n") &&
            std::ranges::count(shape.initialize, epoch + " = 0;\n", &emit::Statement::code) == 1,
            "The sample in a mixed Top box lost p_input activation or its per-evaluation epoch");

    const auto verify = [&](const emit::Shape& candidate) {
        return partition::verifyShape(g, memoryPlan, candidate, 1, &*plan.local);
    };
    const auto rejectActivity = [&](const emit::Shape& broken, std::string_view description) {
        const auto issues = verify(broken);
        require(std::ranges::any_of(issues, [](const auto& issue) {
            return issue.find("activity") != std::string::npos;
        }), "verifyShape accepted " + std::string(description));
    };
    auto broken = shape;
    broken.activity.nodePublications[publisher].groups[0].allCommits = true;
    rejectActivity(broken, "a masked commit group marked as branched");
    broken = shape;
    auto& pairCode = std::ranges::find(broken.nodes[publisher], pairA, &emit::Statement::operation)->code;
    pairCode.replace(pairCode.find("grh_chg_"), 8, "invalid_");
    rejectActivity(broken, "a missing group member");
    broken = shape;
    auto& commitCode = std::ranges::find(broken.nodes[publisher], lastB, &emit::Statement::commitWrite)->code;
    commitCode.replace(commitCode.find(" != "), 4, " == ");
    rejectActivity(broken, "a commit with an inverted group predicate");
    broken = shape;
    broken.nodeEpilogues[publisher].erase(0, epilogue.find(directUpdate(sameWord)));
    rejectActivity(broken, "a missing group flush");
    broken = shape;
    auto& unmasked = std::ranges::find(broken.nodes[publisher], writerOnly, &emit::Statement::operation)->code;
    unmasked.erase(unmasked.find("change_mask & "), std::string_view("change_mask & ").size());
    rejectActivity(broken, "a state publication without its change mask");
    broken = shape;
    broken.activity.values[inlineBoundary].words.front().mask ^= bit(publisher);
    rejectActivity(broken, "an injected boundary activity bit");
    broken = shape;
    broken.activity.stateWords[activity.states[0].begin].readers = 0;
    rejectActivity(broken, "a missing state reader activity bit");
    broken = shape;
    const auto lost = directUpdate(sameWord) + field + ");\n";
    broken.nodeEpilogues[publisher].erase(epilogue.find(lost), lost.size());
    rejectActivity(broken, "a missing accumulated activity notification");
    broken = shape;
    broken.nodeEpilogues[publisher] += "if (" + valueFlag + ") {\n" + activity.valueTableChanged(sharedRow) + "}\n";
    rejectActivity(broken, "a duplicate shared activity publication");

    const auto registers = partition::planShape(f.design, g, memoryPlan, 1, 2, false, &*plan.local,
                                                 false, true, false, true, false, 2);
    require(verify(registers).empty() && std::ranges::find(registers.nodeSegments[publisher].fields,
                "std::uint64_t " + field + " = 0;") != registers.nodeSegments[publisher].fields.end() &&
            activityStatement(registers.nodes[publisher], inlineWrite).find("frame." + field + " |= ") !=
                std::string::npos &&
            registers.nodeEpilogues[publisher].find("activeWord |= frame." + field + ";") != std::string::npos &&
            registers.nodeEpilogues[publisher].find("if (frame." + stateFlag + ")") != std::string::npos,
            "Segment-frame activity failed to preserve shared flags and the same-word register");
    auto brokenFrameArray = registers;
    for (bool counts : {false, true}) {
        auto byteShape = partition::planShape(f.design, g, memoryPlan, 1, 16, counts, &*plan.local,
                                               true, false, true, true, false, 2, true);
        require(verify(byteShape).empty(), "Byte activity verification failed");
        const auto& valueCode = activityStatement(byteShape.nodes[publisher], inlineValue);
        const auto comparison = !counts && !detail::firrtlProvenanceEnabled() ? "next ^ " : "next != ";
        require(valueCode.find(comparison + byteShape.boundarySlots[inlineBoundary]) != std::string::npos,
                "One-bit notification changed its byte or counted comparison");
        const auto guard = byteShape.nodeSegments[publisher - 1].taskEnableBoundary;
        const auto outer = guard ? "if (__builtin_expect((" + byteShape.boundarySlots.at(*guard) +
            " != 0), 0)) {" : std::string{};
        require(guard.has_value() == (!counts && !detail::firrtlProvenanceEnabled()) &&
                (!guard || memoryPlan.boundaries[*guard].value == f.enable) &&
                !byteShape.nodeSegments[publisher].taskEnableBoundary,
                "Only private segmented task data cones may be skipped as a unit");
        if (guard) {
            auto wrongEnable = byteShape;
            wrongEnable.nodeSegments[publisher - 1].taskEnableBoundary = inlineBoundary;
            require(!verify(wrongEnable).empty(), "Verification accepted another task enable");
        }
        if (!counts) {
            auto wrongWidth = byteShape;
            auto& fields = wrongWidth.nodeSegments[publisher].fields;
            const auto it = std::ranges::find(fields, "std::uint8_t " + field + " = 0;");
            require(it != fields.end(), "Missing byte accumulator in the segment frame");
            *it = "std::uint64_t " + field + " = 0;";
            rejectActivity(wrongWidth, "a widened byte accumulator");
        }
        partition::SkeletonOptions options;
        options.maxFunctionOps = 16;
        options.gsimByteBatchBudget = 4 * 1024 * 1024;
        options.dispatch = emit::ComputeDispatch::GsimByte;
        options.activityWordRegisters = false;
        options.dynamicCounts = counts;
        options.elidePerfCounters = true;
        enum class GuardCase { None, Uniform, Fragmented, Pending };
        const auto sharedModel = [&](bool backward, bool forward, GuardCase guards = GuardCase::None,
                                     bool bits = false, bool deltas = false) {
            const bool ranges = guards != GuardCase::None;
            const bool fragmented = guards == GuardCase::Fragmented;
            auto test = byteShape;
            auto order = memoryPlan;
            for (const std::size_t target : {forward ? 24 : 8, 16, fragmented ? 72 : 64}) {
                order.boundaries.push_back({{}, order.compute[16]});
                test.activity.values.emplace_back().words.push_back({word(target), bit(target)});
            }
            auto config = options;
            config.inlineLimits = false;
            for (std::size_t slot = 1; slot <= (fragmented ? 72U : 64U); ++slot) {
                const auto node = memoryPlan.compute[slot];
                const auto mask = slot == 64 ? "0x100000001ULL" : "1U";
                const auto next = "grh_next_" + std::to_string(slot);
                std::string body = "auto " + next + " = grh_storage_0[" + std::to_string(slot) + "];\n" +
                    "const bool try_again = " + next + " != 0;\n";
                if (bits) body += next + (slot <= 32 ? " |= 0x0ULL;\n" : " |= 0x1ULL;\n");
                if (deltas) {
                    // Put the largest values first, including a column crossing UINT32_MAX.
                    const auto delta = slot == 1 ? 255 : 0;
                    const auto index = std::to_string(100000 + delta);
                    body += next + " |= grh_storage_0[" + index + "] | grh_storage_0[" + std::to_string(delta) +
                            "] | grh_storage_0[" + std::to_string(200000 + delta) + "] | ~" + index + "ULL;\n";
                    body += "activateWord(" + index + ", ~" + index + "U);\n";
                    for (const auto span : {256, 65535, 65536})
                        body += next + " |= grh_storage_0[" + std::to_string(90000 + (slot == 1 ? span : 0)) + "];\n";
                    body += next + " |= grh_storage_0[" + std::to_string(4294967200ULL + delta) + "];\n";
                }
                if (guards == GuardCase::Pending)
                    body += "if (try_again) pendingByte |= eligibleByte & 8U;\n";
                const std::string call = backward ? "again |= activateBackward(" : "activateWord(";
                for (int i = 0; i < 64; ++i)
                    body += "if (try_again) " + call + std::to_string(500 + slot) + ", " + mask +
                            (backward ? ", 1ULL);\n" : ");\n");
                body += next + " |= grh_storage_0[" + std::to_string(slot + 260) + "] | grh_storage_0[" +
                        std::to_string(slot - 1) + "] | grh_storage_0[" + std::to_string(slot + 3 + (slot == 64)) + "];\n";
                test.nodes[node] = {{{}, std::move(body)}};
                if (ranges) {
                    auto& guard = test.privateWrites[node];
                    guard.index = "grh_storage_0[42]";
                    guard.other = backward && slot == 29 ? "reset_b" : "reset_a";
                    const bool isolated = (slot >= 16 && slot < 60) || slot == 71;
                    guard.first = fragmented && isolated ? slot * 5 : slot * 3;
                    guard.end = guard.first + 3;
                }
                test.nodeSegments[node] = {};
                test.nodePrologues[node].clear();
                test.nodeEpilogues[node].clear();
            }
            const auto result = partition::planSkeleton(g, order, std::move(test), config, 2);
            std::string code, members;
            for (const auto& field : result.privateMembers) members += field;
            for (const auto& function : result.functions) {
                code += function.tableDefinition + function.parameters;
                for (const auto& statement : function.statements) code += statement.code;
            }
            if (counts || result.provenanceGraph) {
                require(code.find("SharedParams_") == code.npos, "Diagnostic code must retain the original slots");
                return;
            }
            if (bits) {
                require(code.find("grh_v0 |= 0x0ULL;") != code.npos &&
                        code.find("grh_v0 |= 0x1ULL;") != code.npos &&
                        code.find("compute_shared_mask_1(") != code.npos,
                        "Preserve zero and one as distinct shared-body literals");
                return;
            }
            if (deltas) {
                require(members.find("uint8_t f1;") != members.npos &&
                        members.find("uint16_t f7;") != members.npos &&
                        members.find("uint16_t f8;") != members.npos &&
                        members.find("uint32_t f9;") != members.npos &&
                        members.find("uint8_t f10;") != members.npos &&
                        code.find("{1U,155536,256,65535,501,1,255,255,4,}") != code.npos &&
                        code.find("{1U,90000,0,0,502,2,0,0,5,}") != code.npos,
                        "Shared subscript deltas lost width boundaries or stable row order");
                require(code.find("[static_cast<std::size_t>(p.f1 + 100000ULL)]") != code.npos &&
                        code.find("[static_cast<std::size_t>(p.f1)]") != code.npos &&
                        code.find("[static_cast<std::size_t>(p.f1 + 200000ULL)]") != code.npos &&
                        code.find("~static_cast<std::uint64_t>(p.f1 + 100000ULL)") != code.npos &&
                        code.find("activateWord(static_cast<std::size_t>(p.f1 + 100000ULL), "
                                  "~static_cast<std::uint32_t>(p.f1 + 100000ULL))") != code.npos &&
                        code.find("[static_cast<std::size_t>(p.f10 + 4294967200ULL)]") != code.npos,
                        "Shared aliases must reconstruct their own base before applying the original type");
                return;
            }
            const bool filtered = code.find("grh_live & (") != code.npos;
            const bool partial = code.find("(pendingByte >> 1U) & 127U & static_cast<unsigned>") != code.npos;
            if (guards == GuardCase::Pending) {
                require(!filtered && !partial && code.find("(pendingByte & grh_run_mask) & ~grh_done") != code.npos &&
                        code.find("compute_shared_mask_0(1U, 254U, kSharedParams_0 + 0") != code.npos,
                        "A shared run with same-byte wakeups must read the live pending bits");
                return;
            }
            require(members.find("uint64_t f2;") < members.find("uint16_t f1;") &&
                    members.find("uint16_t f1;") < members.find("uint8_t f0;") &&
                    members.find("struct SharedParams_0 {") != members.npos &&
                    members.find("sizeof(SharedParams_0) == 16") != members.npos &&
                    code.find("auto grh_v0 = grh_storage_0[") != code.npos &&
                    code.find("grh_storage_0[static_cast<std::size_t>(p.f0) + 260U]") != code.npos &&
                    code.find("grh_storage_0[static_cast<std::size_t>(p.f0) - 1U]") != code.npos &&
                    code.find("grh_storage_0[static_cast<std::size_t>(p.f0) + 3U]") == code.npos &&
                    code.find("const SharedParams_0& __restrict__ p") != code.npos &&
                    (code.find("__restrict__ p, bool& again") != code.npos) == backward &&
                    (!backward || code.find("again |= activateBackward(static_cast<std::size_t>(p.f1)") != code.npos) &&
                    code.find("static_cast<std::uint64_t>(p.f2)") != code.npos &&
                    code.find("0x100000001ULL") != code.npos,
                    "Shared candidate lost its mask, natural alignment or continuation parameter");
            require(filtered == (ranges && !forward && !backward),
                    "Shared write filtering needs stable inputs, no forward wake and the same bypass");
            require(partial == ranges, "A contiguous partial byte needs its own relative range mask");
            if (fragmented) {
                require(code.find("0x800fffffffffff00ULL | ") != code.npos &&
                        code.find(" - 24ULL) < 24ULL") != code.npos &&
                        code.find("52U + (static_cast<std::uint64_t>(grh_storage_0[42]) - 180ULL)") != code.npos &&
                        code.find("(reset_a) ? ~0ULL") != code.npos,
                        "Irregular rows must pass through, retaining bit 63 and the positions of later ranges");
                return;
            }
            const std::string end = backward ? "], again);" : "]);";
            require(code.find("(pendingByte >> 1U) & 127U") != code.npos &&
                    code.find("compute_shared_mask_0(grh_m, kSharedParams_0 + 0") != code.npos &&
                    code.find("__builtin_expect(hasActivity(0), 0)") != code.npos &&
                    code.find("__builtin_expect((pendingByte &") == code.npos &&
                    code.find("compute_shared_0(kSharedParams_0[63" + end) != code.npos,
                    "Shared spans must preserve partial-byte dispatch");
            if (filtered)
                require(code.find("(reset_a) ? ~0ULL") != code.npos && code.find(" - 24ULL) < 168ULL") != code.npos &&
                        code.find(" / 3ULL)") != code.npos, "Shared writes lost the unaligned range origin or stride");
            if (forward) {
                require(code.find("__builtin_expect(hasByteActivity<7>(1U), 0)") != code.npos &&
                        code.find("compute_shared_bytes_0(1U, 7U, kSharedParams_0 + 7") != code.npos &&
                        code.find("!(grh_byte & 7U) && !hasActivity(grh_byte >> 3)") != code.npos &&
                        code.find("Sync::clearByte(active_[grh_byte], 255);") != code.npos &&
                        code.find("grh_rows[static_cast<unsigned>(__builtin_ctz(grh_m))]") != code.npos &&
                        code.find("grh_m &= grh_m - 1U;") != code.npos,
                        "A wake into a later byte must retain live reads");
            } else {
                require(code.find("takeByteActivity<7>(1)") != code.npos &&
                        code.find("compute_shared_mask_0(grh_bits, kSharedParams_0 + 7") != code.npos &&
                        code.find("std::uint64_t grh_m") != code.npos &&
                        code.find("__builtin_ctzll(grh_m)") != code.npos,
                        "An independent shared span must issue one unaligned mask");
            }
        };
        sharedModel(false, true);
        sharedModel(true, true);
        sharedModel(false, false);
        sharedModel(true, false);
        sharedModel(false, false, GuardCase::Uniform);
        sharedModel(false, false, GuardCase::Fragmented);
        sharedModel(false, false, GuardCase::Pending);
        sharedModel(false, true, GuardCase::Uniform);
        sharedModel(true, false, GuardCase::Uniform);
        sharedModel(false, false, GuardCase::None, true);
        sharedModel(false, false, GuardCase::None, false, true);
        if (!counts && !detail::firrtlProvenanceEnabled()) {
            enum class TagCase { Private, Observed, Written, RowDependent, Wide, OneTarget, OtherStore,
                                 Mux, MuxWrite, Escaped, MutatingCast, MutatingLoad, Renumbered,
                                 LastByte, TagOutOfBounds, ValidOutOfBounds };
            const auto tags = [&](TagCase mode) {
                auto test = byteShape;
                const auto pool = std::string(mode == TagCase::Renumbered ? "grh_storage_9132" : "grh_storage_777");
                test.members.push_back((mode == TagCase::Wide ? "std::array<std::uint16_t, 32> " :
                                                                "std::array<std::uint8_t, 32> ") + pool + "{};");
                const auto local = [](unsigned i) { return "grh_l_" + std::to_string(i); };
                const auto cell = [&](unsigned i) {
                    if (mode == TagCase::Renumbered) i += 12;
                    if (mode == TagCase::LastByte && i == 7) i = 31;
                    if (mode == TagCase::TagOutOfBounds && i == 2) i = 32;
                    if (mode == TagCase::ValidOutOfBounds && i == 5) i = 32;
                    return pool + "[" + std::to_string(i) + "]";
                };
                for (unsigned slot = 8; slot < 64; ++slot) {
                    const auto node = memoryPlan.compute[slot];
                    const auto state = "grh_state_2[" + std::to_string(slot) + "]";
                    std::string body;
                    for (unsigned i = 0; i < 12; ++i) body += "std::uint8_t " + local(i) + "{};\n";
                    body += "grh_l_0 = " + state + ";\n";
                    const auto binary = [&](unsigned dest, std::string lhs, std::string op, unsigned rhs) {
                        body += local(dest) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" +
                                lhs + ") " + op + " static_cast<std::uint32_t>(" + local(rhs) + ")));\n";
                    };
                    for (unsigned i = 0; i < 4; ++i) {
                        binary(2 * i + 1, cell(i + (mode == TagCase::RowDependent ? slot % 2 : 0)), "==", 0);
                        binary(2 * i + 2, cell(i + 4), "&", 2 * i + 1);
                    }
                    binary(9, local(2), "|", 4);
                    binary(10, local(9), "|", 6);
                    binary(11, local(10), "|", 8);
                    if (mode == TagCase::Mux || mode == TagCase::MuxWrite || mode == TagCase::Renumbered) {
                        const auto selector = cell(8 + slot % 8);
                        body += "grh_l_11 = static_cast<std::uint8_t>((__builtin_unpredictable((" +
                                selector + " != 0)) ? grh_l_11 : grh_l_0));\n";
                        if (mode == TagCase::MuxWrite) body += selector + " = grh_l_11;\n";
                    }
                    if (mode == TagCase::MutatingCast)
                        body += "grh_l_11 |= static_cast<std::uint32_t>(" + cell(0) + "++);\n";
                    if (mode == TagCase::MutatingLoad)
                        body += "const auto grh_l_12 = " + cell(0) + "++;\n";
                    if (mode == TagCase::Escaped) body += "auto* alias = &" + cell(0) + ";\n";
                    if (mode == TagCase::Observed) body += "grh_l_11 |= grh_l_5;\n";
                    if (mode == TagCase::Written) body += cell(1) + " = grh_l_11;\n";
                    body += "{\nconst auto next = grh_l_11;\n"
                        "const std::uint8_t change_bit = static_cast<std::uint8_t>(next != " + state + ");\n" +
                        (mode == TagCase::OtherStore ? "grh_state_2[0]" : state) + " = next;\n" +
                        "Sync::orByte(active_[" + std::to_string(slot + 100) + "], change_bit);\n";
                    if (mode != TagCase::OneTarget) body += "Sync::orByte(active_[99], static_cast<std::uint8_t>(change_bit << 1));\n";
                    body += "}\n";
                    test.nodes[node] = {{{}, std::move(body)}};
                    test.nodeSegments[node] = {};
                    test.nodePrologues[node].clear();
                    test.nodeEpilogues[node].clear();
                }
                const auto result = partition::planSkeleton(g, memoryPlan, std::move(test), options, 1);
                std::string code;
                for (const auto& function : result.functions)
                    if (function.name == "compute_shared_mask_0")
                        for (const auto& statement : function.statements) code += statement.code;
                const bool packed = mode == TagCase::Private || mode == TagCase::OneTarget ||
                                    mode == TagCase::OtherStore || mode == TagCase::Mux ||
                                    mode == TagCase::Renumbered || mode == TagCase::LastByte;
                require(code.find("__builtin_ctzll") != code.npos &&
                        (code.find("grh_tags = {") < code.find("do {")) == packed &&
                        (code.find("0x0101010101010101ULL") != code.npos) == packed &&
                        (code.find("grh_v5{};") == code.npos) == packed,
                        "Only private byte tags with invariant read-only sources can be packed");
                require((code.find("if (change_bit) {\ngrh_state_2[") != code.npos) ==
                        (mode != TagCase::OneTarget && mode != TagCase::OtherStore),
                        "Only the compared destination and multiple matching notifications may be guarded");
            };
            for (auto mode : {TagCase::Private, TagCase::Observed, TagCase::Written, TagCase::RowDependent,
                              TagCase::Wide, TagCase::OneTarget, TagCase::OtherStore,
                              TagCase::Mux, TagCase::MuxWrite, TagCase::Escaped, TagCase::MutatingCast,
                              TagCase::MutatingLoad, TagCase::Renumbered, TagCase::LastByte,
                              TagCase::TagOutOfBounds, TagCase::ValidOutOfBounds}) tags(mode);
        }
        const auto bulk = [&](bool gap, bool feedback, bool guarded = false, bool address = false) {
            auto test = byteShape;
            auto order = memoryPlan;
            const auto node = order.compute[16];
            const auto flag = emit::ActivityPlan::changeName(16, 0);
            auto& members = order.nodes[node].members;
            members = {pairA, pairB, sharedA, sharedB};
            auto& plan = test.activity.nodePublications[node];
            plan = {};
            plan.groups.push_back({{}, members, false});
            test.nodeSegments[node] = {};
            test.nodePrologues[node] = "std::uint8_t " + flag + " = 0;\n";
            test.nodeEpilogues[node].clear();
            test.nodes[node].clear();
            for (std::size_t index = 0; index < members.size(); ++index) {
                const auto destination = "grh_storage_0[" + std::to_string(8 + index + (gap && index > 1)) + "]";
                const std::string source = feedback && index == 2 ? "grh_storage_0[8]" : "grh_storage_0[6]";
                test.nodes[node].push_back({members[index], "{\nauto next = static_cast<std::uint8_t>(" +
                    source + ");\n" + flag + " |= static_cast<std::uint8_t>(next != " + destination +
                    ");\n" + destination + " = next;\n}\n"});
            }
            if (address)
                test.nodes[node].insert(test.nodes[node].begin() + 1,
                                        emit::Statement{{}, "std::memcmp(&grh_storage_0[6], bytes, 4);\n"});
            if (guarded) {
                test.nodes[node].insert(test.nodes[node].begin() + 1, emit::Statement{{}, "if (enable) {\n"});
                test.nodes[node].push_back({{}, "}\n"});
            }
            const auto model = partition::planSkeleton(g, order, std::move(test), options, 1);
            std::string code;
            for (const auto& function : model.functions)
                for (const auto& statement : function.statements) code += statement.code;
            const bool combined = code.find("std::memcmp(&grh_storage_0[8], grh_bulk_values") != code.npos;
            require(combined == (!counts && !gap && !feedback && !guarded && !address &&
                                 !detail::firrtlProvenanceEnabled()),
                    "Bulk byte commits require a private contiguous range with no intervening reads");
        };
        bulk(false, false);
        bulk(true, false);
        bulk(false, true);
        bulk(false, false, true);
        bulk(false, false, false, true);
        const auto halfwordChanges = [&](std::size_t count, bool mixed, bool shared = false) {
            auto test = byteShape;
            auto order = memoryPlan;
            for (std::size_t slot = 16; slot < (shared ? 32U : 17U); ++slot) {
                const auto node = order.compute[slot];
                const auto flag = emit::ActivityPlan::changeName(slot, 0);
                auto& plan = test.activity.nodePublications[node];
                plan = {};
                plan.groups.push_back({{}, std::vector<OperationId>(count, pairA), false});
                test.nodeSegments[node] = {};
                test.nodePrologues[node] = "std::uint8_t " + flag + " = 0;\n";
                test.nodeEpilogues[node] = "if (" + flag + ") notify();\n";
                test.nodes[node].clear();
                for (std::size_t index = 0; index < count; ++index) {
                    const auto cell = (slot - 16) * count + index;
                    const auto destination = "grh_storage_2[" + std::to_string(cell) + "]";
                    const auto source = mixed && index == 4 ? "input" : "0x8001ULL";
                    test.nodes[node].push_back({pairA, std::string("{\nauto next = static_cast<std::uint16_t>(") +
                        source + ");\n" + flag + " |= static_cast<std::uint8_t>(next != " + destination +
                        ");\n" + destination + " = next;\n}\n"});
                }
            }
            const auto model = partition::planSkeleton(g, order, std::move(test), options, 1);
            std::string code;
            for (const auto& function : model.functions)
                for (const auto& statement : function.statements) code += statement.code;
            const bool reduce = !counts && count >= 16 && !mixed && !detail::firrtlProvenanceEnabled();
            if (shared && reduce) {
                require(code.find("grh_diff_") == code.npos && code.find(" |= next ^ grh_storage_2[") != code.npos,
                        "Halfword reduction locals must not prevent sharing across slots");
                return;
            }
            require((code.find("grh_diff_16_0") != code.npos) == reduce,
                    "Only complete long constant halfword groups use XOR reduction");
            if (reduce) {
                const auto flag = emit::ActivityPlan::changeName(16, 0);
                const auto last = code.find("grh_diff_16_0 |= next ^ grh_storage_2[15];\ngrh_storage_2[15] = next;");
                const auto normalize = code.find(flag + " = grh_diff_16_0 != 0;");
                const auto notify = code.find("if (" + flag + ") notify();");
                require(last < normalize && normalize < notify && notify != code.npos &&
                        code.find(flag + " |=") == code.npos && code.find("std::uint16_t grh_diff_16_0 = 0;") < last,
                        "Accumulate before storing and normalize the wakeup bit before publication");
            }
        };
        halfwordChanges(15, false);
        halfwordChanges(16, false);
        halfwordChanges(16, true);
        halfwordChanges(16, false, true);
        for (unsigned variant = 0; variant < 4; ++variant) {
            auto test = byteShape;
            const auto node = memoryPlan.compute[16];
            auto& statements = test.nodes[node];
            statements.clear();
            for (unsigned j = 0; j < 8; ++j) {
                const auto dst = "grh_storage_9[" + std::to_string(j + (variant == 1 && j >= 4)) + "]";
                const auto flag = "frame.grh_chg_16_" + std::to_string(variant == 2 && j >= 4 ? 1 : 0);
                const auto shift = std::to_string(1 + j + (variant == 3 && j >= 4));
                statements.push_back({{}, "{\nauto next = static_cast<std::uint8_t>(((static_cast<std::uint32_t>(((grh_runtime::"
                    "loadBitIntLimb(grh_storage_7[0], 0U) >> " + shift + "U) & 0x1ULL))) & 0x1ULL));\n" +
                    flag + " |= static_cast<std::uint8_t>(next != " + dst + ");\n" + dst + " = next;\n}\n"});
            }
            statements.push_back({{}, "consume(frame.grh_chg_16_0);\n"});
            auto& segments = test.nodeSegments[node];
            segments = {};
            segments.ends = {8, 9};
            segments.fields = {"std::uint8_t grh_chg_16_0{};", "std::uint8_t grh_chg_16_1{};"};
            const auto model = partition::planSkeleton(g, memoryPlan, std::move(test), options, 1);
            std::string code;
            for (const auto& function : model.functions)
                if (function.name == "compute_node_" + std::to_string(node) + "_segment_0")
                    for (const auto& statement : function.statements) code += statement.code;
            require(!code.empty() && (code.find("publishBitBytes") != code.npos) == (variant == 0 && !counts && !model.provenanceGraph),
                    "Pack only consecutive one-bit publications with a common change flag");
        }
        const auto maskedChain = [&](bool gap, std::size_t extraUse, std::size_t bitCount = 0,
                                     std::size_t bitwiseCount = 0) {
            auto test = byteShape;
            const auto node = memoryPlan.compute[16];
            auto& statements = test.nodes[node];
            std::string declarations;
            const auto local = [](std::size_t id) { return "grh_l_" + std::to_string(id); };
            for (std::size_t id = 0; id <= 32; ++id)
                declarations += "std::uint8_t " + local(id) + "{};\n";
            statements = {{{}, declarations + "grh_l_0 = 0;\n"}};
            for (std::size_t id = 1; id <= 16; ++id) {
                const auto enable = std::to_string(40 + id + (gap && id >= 8));
                if (id <= bitwiseCount) {
                    statements.push_back({{}, local(id) +
                        " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_2[" + enable +
                        "]) & static_cast<std::uint32_t>(frame.grh_locals_3[" + std::to_string(id) + "])));\n"});
                    continue;
                }
                if (id <= bitCount) {
                    statements.push_back({{}, local(id) +
                        " = static_cast<std::uint8_t>(((grh_storage_2[" + enable +
                        "] != 0) & frame.grh_locals_3[" + std::to_string(id) + "]));\n"});
                    continue;
                }
                statements.push_back({{}, local(id) +
                    " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>((grh_storage_2[" +
                    enable + "] != 0))) & static_cast<std::uint32_t>(frame.grh_locals_3[" +
                    std::to_string(id) + "])));\n"});
            }
            for (std::size_t id = 1; id <= 16; ++id) {
                statements.push_back({{}, local(id + 16) +
                    " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" +
                    local(id == 1 ? 0 : id + 15) + ") | static_cast<std::uint32_t>(" + local(id) + ")));\n"});
            }
            if (extraUse) statements.push_back({{}, "consume(" + local(extraUse) + ");\n"});
            statements.push_back({{}, "frame.grh_locals_3[0] = grh_l_32;\n"});
            statements.push_back({{}, "consume(frame.grh_locals_3[0]);\n"});
            auto& segments = test.nodeSegments[node];
            segments = {};
            segments.ends = {statements.size() - 1, statements.size()};
            segments.fields = {"std::uint8_t grh_locals_3[17];"};
            const auto model = partition::planSkeleton(g, memoryPlan, std::move(test), options, 1);
            std::string code;
            const auto name = "compute_node_" + std::to_string(node) + "_segment_0";
            for (const auto& function : model.functions) {
                if (function.name != name) continue;
                for (const auto& statement : function.statements) code += statement.code;
            }
            require(!code.empty(), "Missing masked chain segment");
            if (counts || model.provenanceGraph || gap || extraUse || (bitCount && bitCount != 16) ||
                (bitwiseCount && bitwiseCount != 16)) {
                require(code.find("maskedOrBytes<") == code.npos && code.find("grh_l_24 = ") != code.npos,
                        "Discontinuous, observed or diagnostic byte chains must stay scalar");
            } else {
                const auto arguments = bitwiseCount ? "16, true" : "16";
                require(code.find(std::string("grh_runtime::maskedOrBytes<") + arguments +
                                  ">(&grh_storage_2[41], &frame.grh_locals_3[1])") != code.npos &&
                        (code.find("&frame.grh_locals_3[1]) & 1U;") != code.npos) == (bitCount == 16) &&
                        code.find("grh_l_32 = static_cast<std::uint8_t>(grh_l_0 | grh_l_1);") != code.npos &&
                        code.find("grh_l_24") == code.npos && code.find("grh_l_16") == code.npos,
                        "A private contiguous byte chain must preserve the incoming value and final result");
            }
        };
        maskedChain(false, 0);
        maskedChain(true, 0);
        maskedChain(false, 8);
        maskedChain(false, 24);
        maskedChain(false, 0, 16);
        maskedChain(false, 0, 8);
        maskedChain(false, 0, 0, 16);
        maskedChain(false, 0, 0, 8);
        maskedChain(false, 0, 16, 8);
        maskedChain(true, 0, 0, 16);
        maskedChain(false, 24, 0, 16);
        const auto groupedRows = [&](bool multiple) {
            auto test = byteShape;
            for (std::size_t slot = 8; slot < 32; ++slot) {
                const auto node = memoryPlan.compute[slot];
                const auto flag = "grh_chg_" + std::to_string(slot) + "_0";
                std::string body = "std::uint8_t " + flag + " = 0;\n";
                for (auto i : {0, 1}) {
                    const auto index = std::to_string(slot * 2 + i);
                    const auto next = "grh_next_" + index;
                    const auto state = "grh_state_0[" + index + "]";
                    body += "const auto " + next + " = grh_storage_0[" + index + "];\n" +
                        flag + " |= static_cast<std::uint8_t>(" + next + " != " + state + ");\n" +
                        state + " = " + next + ";\n";
                }
                body += "Sync::orByte(active_[99], " + (slot % 8 ? "static_cast<std::uint8_t>(" + flag +
                    " << " + std::to_string(slot % 8) + ")" : flag) + ");\n";
                if (multiple) body += "Sync::orByte(active_[100], static_cast<std::uint8_t>(-" + flag + ") & 3U);\n";
                test.nodes[node] = {{{}, body}};
                test.nodeSegments[node] = {};
                test.nodePrologues[node].clear();
                test.nodeEpilogues[node].clear();
            }
            const auto result = partition::planSkeleton(g, memoryPlan, std::move(test), options, 1);
            std::string code;
            for (const auto& function : result.functions)
                for (const auto& statement : function.statements) code += statement.code;
            require(code.find("takeByteActivity<3>(1)") != code.npos &&
                    countText(code, "compute_shared_mask_0(grh_bits, kSharedParams_0 + 0)") == 1 &&
                    code.find("Sync::orByte(active_[99], static_cast<std::uint8_t>(-grh_v") != code.npos,
                    "Grouped commits for bits 0..7 must use one contiguous parameter table");
            require((code.find("if (grh_v0) {\nSync::orByte(active_[99]") != code.npos) == multiple,
                    "Only multiple grouped notifications should use a shared change guard");
        };
        if (!counts && !detail::firrtlProvenanceEnabled()) {
            groupedRows(false);
            groupedRows(true);
        }
        if (!counts && !detail::firrtlProvenanceEnabled()) {
            auto config = options;
            config.gsimByteNodeBudget = 1;
            auto test = byteShape;
            auto order = memoryPlan;
            for (const auto slot : {32, 33, 34, 40, 41, 42})
                order.nodes[order.compute[slot]].members = {pairA};
            const auto setBody = [&](std::size_t slot, std::string body) {
                const auto node = memoryPlan.compute[slot];
                test.nodes[node] = {{{}, std::move(body)}};
                test.nodeSegments[node] = {};
                test.nodePrologues[node].clear();
                test.nodeEpilogues[node].clear();
            };
            // Six clones may share a wide row. Five with the same fixed size may not.
            for (std::size_t slot : {32, 34, 40, 42}) {
                const auto index = std::to_string(slot);
                setBody(slot, "const auto word = static_cast<std::uint64_t>("
                              "grh_runtime::loadBitIntLimb(grh_storage_7[0], " + index + "U));\n"
                              "grh_storage_8[" + index + "] = word;\n"
                              "activateWord(500, 123456789ULL);\n");
            }
            setBody(33, "grh_storage_9[0] = 1U;\n");
            setBody(41, "grh_storage_8[42] = 2U;\n");
            for (std::size_t slot = 8; slot < 25; ++slot) {
                const auto bytes = slot < 14 ? 3 : 6;
                std::string body = "grh_runtime::updateBytes<" + std::to_string(bytes) +
                                   ">(destination, source);\n";
                body += "std::memmove(destination, source, " + std::to_string(slot < 20 ? 20 : 21) +
                        "U * sizeof(std::uint8_t));\n";
                // Distinct odd strides keep all 100 columns independent of
                // both fixed displacements and power-of-two index scaling.
                for (std::size_t column = 1; column <= 100; ++column)
                    body += "grh_storage_0[" + std::to_string(slot * (2 * column - 1)) + "] = 1U;\n";
                setBody(slot, std::move(body));
            }
            const std::array<std::string, 3> notifications{
                "change_bit", "static_cast<std::uint8_t>(change_bit << 3)",
                "static_cast<std::uint8_t>(-change_bit) & 5U"};
            for (std::size_t i = 0; i < notifications.size(); ++i) {
                const auto& bits = notifications[i];
                setBody(i + 1, "const std::uint8_t change_bit = changed;\n"
                    "pendingByte |= " + bits + " & eligibleByte;\n"
                    "again |= (" + bits + " & ~active_[1]) != 0;\n"
                    "active_[1] |= " + bits + ";\n");
            }
            const auto sparseCount = [&](std::string index, bool address = false, bool effect = false) {
                auto copy = test;
                const auto body = address ? "std::memcpy(&grh_storage_8[" + index + "], src, 4U);\n" :
                                            "grh_storage_8[" + index + "] = 2U;\n";
                copy.nodes[memoryPlan.compute[41]] = {{{}, body}};
                const auto model = partition::planSkeleton(g, effect ? memoryPlan : order, std::move(copy), config, 1);
                std::size_t count = 0;
                for (const auto& function : model.functions)
                    for (const auto& statement : function.statements)
                        count += countText(statement.code, "(grh_m, 64U, kSharedParams_");
                return count;
            };
            require(sparseCount("0") == 2 && sparseCount("index") == 1 && sparseCount("40", true) == 1 &&
                    sparseCount("0", false, true) == 0,
                    "Do not cross effects, dynamic or address-taken storage even if the first cell is disjoint");
            const auto result = partition::planSkeleton(g, order, std::move(test), config, 1);
            std::string code;
            for (const auto& function : result.functions)
                for (const auto& statement : function.statements) code += statement.code;
            require(countText(code, "grh_runtime::updateBytes<3>") == 1 &&
                    countText(code, "grh_runtime::updateBytes<6>") == 6 &&
                    countText(code, "20U * sizeof(std::uint8_t)") == 2 &&
                    countText(code, "21U * sizeof(std::uint8_t)") == 5,
                    "Wide outlined clones must respect fixed sizes and the six-site threshold");
            const auto helper = std::ranges::find(result.functions, "compute_shared_mask_0", &emit::ModelFunction::name);
            require(code.find("compute_shared_sparse_") != code.npos &&
                    countText(code, "(grh_m, 64U, kSharedParams_") == 1 &&
                    code.find("grh_rows[(grh_map >> (grh_b * 3U)) & 7U]") != code.npos &&
                    code.find("grh_storage_8[42] = 2U;") != code.npos,
                    "Sparse bits 0 and 2 must map to rows 0 and 1 only across independent slots");
            require(helper != result.functions.end() &&
                    code.find("compute_shared_mask_0(1U, 14U, kSharedParams_0 + 0") != code.npos &&
                    helper->tableDefinition.find("    {1U,},\n    {8U,},\n    {5U,},") != code.npos &&
                    countText(code, "static_cast<std::uint8_t>(-change_bit) & static_cast<std::uint32_t>(p.f0)") == 3,
                    "Bare, shifted and multibit notifications must share one mask column in slot order");
        }
        const auto model = partition::planSkeleton(g, memoryPlan, std::move(byteShape), options, 1);
        std::string caller, batches;
        bool guardedFrame = false;
        std::size_t accumulators = 0;
        for (const auto& function : model.functions) {
            std::string code;
            for (const auto& statement : function.statements) code += statement.code;
            if (function.name == (counts ? "p_compute" : "p_compute_event")) caller += code;
            if (function.name.starts_with("p_compute_batch_")) batches += code;
            if (guard && code.find(outer + "GRHFrame_" + std::to_string(publisher - 1) + " frame;") != code.npos)
                guardedFrame = true;
            if (function.name.find("_segment_") == std::string::npos) continue;
            require(code.find_first_not_of(" \t\r\n") != std::string::npos, "Empty segment function");
            const auto locals = countText(code, counts ? "std::uint64_t grh_seg_active_mask_" :
                                                         "std::uint8_t grh_seg_active_mask_");
            require(countText(code, "std::uint64_t grh_seg_chg_") ==
                    countText(code, " |= static_cast<std::uint8_t>(grh_seg_chg_"),
                    "Each local change bit must flush once");
            if (!locals) continue;
            require(function.parameters.find("& __restrict__ frame") != std::string::npos &&
                    countText(code, " |= grh_seg_active_mask_") == locals,
                    "Each segment accumulator must flush once to its private frame");
            accumulators += locals;
        }
        require(guardedFrame == guard.has_value(), "The task enable must guard the frame and its segment calls");
        require(accumulators && batches.find("hasActivity(") != std::string::npos &&
                (caller.find("hasActivity<2>(0)") != std::string::npos) == !counts &&
                (!counts || caller.find("hasActivity<") == std::string::npos),
                "Keep live word guards and disable caller batch skipping for dynamic counts");
    }
    brokenFrameArray.nodeSegments[publisher].fields.push_back("std::uint64_t r19_frame_probe[1];");
    brokenFrameArray.nodes[publisher].front().code += "frame.r19_frame_probe[1] = 0;\n";
    const auto frameIssues = verify(brokenFrameArray);
    require(std::ranges::any_of(frameIssues, [](const auto& issue) {
                return issue.find("inconsistent segment frame storage") != std::string::npos;
            }), "verifyShape accepted an out-of-range occupied frame-array slot");
    const auto dynamic = partition::planShape(f.design, g, memoryPlan, 1, 64, true, &*plan.local);
    require(!shape.activity.perfCounters && registers.activity.perfCounters && dynamic.activity.perfCounters,
            "Only explicit or dynamic counting should enable performance counters");
    require(verify(dynamic).empty() &&
            activityStatement(dynamic.nodes[publisher], inlineWrite).find("grh_count_changed = true;") !=
                std::string::npos &&
            activityStatement(dynamic.nodes[publisher], inlineValue).find("grh_count_changed |= change_mask != 0;") !=
                std::string::npos &&
            dynamic.nodeEpilogues[publisher].find("countActive(" + std::to_string(sameWord) + ", " + field + ");") !=
                std::string::npos,
            "Coalescing lost the change counters or activity accounting");

    const std::filesystem::path artifacts(WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR);
    const auto checkpoint = artifacts / "schedule-v2-event-activity.json";
    std::filesystem::create_directories(artifacts);
    SessionStore checkpointSession;
    install(checkpointSession);
    const auto checkpointOption = "-checkpoint=" + checkpoint.string();
    runSchedulePass(f.design, checkpointSession, "grhsim-partition-verify-events", {"-in-memory", checkpointOption});
    auto reloaded = LoadJson().loadFile(checkpoint);
    SessionStore diskSession;
    const auto& diskPlan = prepareVerifiedSchedule(reloaded, diskSession);
    const auto& diskGraph = *reloaded.findGraph("top");
    requireSamePlan(g, memoryPlan, diskGraph, diskPlan);
    requireSameEventLocalPlan(g, memorySession, diskGraph, diskSession);
    requireSameShape(shape, requireSessionValue<transform::event_staged::SessionPlan>(
        &diskSession, transform::event_staged::planSessionKey(diskGraph)).shape.value());
    std::cout << "R13 event activity: 4 inline change combinations, 9-word shared rows, writer/reader/NBA, "
                 "call guards and epoch, segmented/register/dynamic paths, 4 verifier mutations and v2 parity\n";
}

void requireBoxEvent(const partition::Schedule& schedule, OperationId operation, EventKind kind,
                     const partition::Gate& detectors = {})
{
    const auto& event = schedule.nodes.at(ownerOf(schedule, operation)).snEvent;
    require(event && event->kind == kind && event->detectors == detectors,
            "Wrong scheduling event after checkpoint reload");
}

void requireUnscheduled(const partition::Schedule& schedule, OperationId operation)
{
    const auto unit = std::ranges::find(schedule.units, operation);
    require(unit != schedule.units.end() && schedule.semanticOwners.at(unit - schedule.units.begin()) ==
            partition::noSemanticOwner, "An empty-demand operation must remain unscheduled");
    require(std::ranges::none_of(schedule.nodes, [&](const auto& node) {
                return std::ranges::find(node.members, operation) != node.members.end();
            }), "An empty-demand operation acquired a box and an activity bit");
}

void testEventWriteDataCopies()
{
    EventFixture f;
    f.declareRegister("other");
    const auto shared = f.invert("shared", f.data);
    const auto source = f.value(shared);
    const auto first = f.write("first", "reg", f.clk, f.enable, source);
    const auto second = f.write("second", "other", f.rst, f.enable, source);
    constexpr std::string_view mode[]{"-partition-mode=event-two-layer"};
    f.runPass("grhsim-partition-cones", mode);
    f.pass("grhsim-partition-coarsen");
    const auto before = f.graph.operations().size();
    const auto merge = [&](std::string_view budget, std::string_view boundary, std::string_view capacity) {
        const std::string_view args[]{budget, boundary, capacity};
        f.runPass("grhsim-partition-merge", args);
        f.runPass("grhsim-partition-verify-events", {});
        return partition::readSchedule(f.graph);
    };
    for (const auto epsilon : {"-epsilon=0", "-epsilon=0.001"})
        require(merge(epsilon, "-boundary-cost=8", "-capacity=1").copies.empty(),
                "Insufficient static budget must preserve the shared producer");
    require(merge("-epsilon=1", "-boundary-cost=2", "-capacity=1").copies.empty(),
            "A write copy needs strictly positive savings");

    for (const auto capacity : {"-capacity=1", "-capacity=15"}) {
        const auto schedule = merge("-epsilon=1", "-boundary-cost=8", capacity);
        require(schedule.copies.size() == 1 && f.graph.operations().size() == before + 1,
                "Repacking must reuse the single event write copy");
        const auto& copy = schedule.copies.front();
        require(copy.original == shared && copy.destination == ownerOf(schedule, copy.copy) &&
                copy.destination == ownerOf(schedule, second) &&
                f.graph.opOperands(first)[2] == source && f.graph.opOperands(second)[2] == f.value(copy.copy) &&
                std::ranges::equal(f.graph.opOperands(copy.copy), f.graph.opOperands(shared)),
                "The cloned data must feed only the second writer in its own box");
        requireBoxEvent(schedule, shared, EventKind::Gate, {f.clk});
        requireBoxEvent(schedule, copy.copy, EventKind::Gate, {f.rst});
    }
    const auto json = StoreJson().storeToString(f.design);
    require(json.has_value(), "Cannot store the replicated event graph");
    auto reloaded = LoadJson().load(*json);
    const auto& graph = *reloaded.findGraph("top");
    const auto restored = partition::readSchedule(graph);
    require(restored.copies.size() == 1 &&
            restored.copies.front().destination == ownerOf(restored, restored.copies.front().copy) &&
            restored.copies.front().original == graph.findOperation("shared"),
            "The event checkpoint must restore copy origin and owner");

    EventFixture protectedUses;
    const auto guarded = protectedUses.invert("guarded", protectedUses.data);
    const auto direct = protectedUses.value(guarded);
    protectedUses.write("both", "reg", protectedUses.clk, direct, direct, 0);
    protectedUses.write("peer", "reg", protectedUses.rst, direct, direct, 1);
    const auto port = protectedUses.invert("port", protectedUses.enable);
    protectedUses.graph.bindOutputPort("observable", protectedUses.value(port));
    protectedUses.write("data1", "reg", protectedUses.clk, direct, protectedUses.value(port), 2);
    protectedUses.write("data2", "reg", protectedUses.rst, direct, protectedUses.value(port), 3);
    SessionStore session;
    runSchedulePass(protectedUses.design, session, "grhsim-partition-cones",
                    {"-in-memory", "-partition-mode=event-two-layer"});
    runSchedulePass(protectedUses.design, session, "grhsim-partition-coarsen", {"-in-memory"});
    runSchedulePass(protectedUses.design, session, "grhsim-partition-merge", {"-in-memory", "-epsilon=1"});
    runSchedulePass(protectedUses.design, session, "grhsim-partition-verify-events", {"-in-memory"});
    const auto& protectedSchedule = requireSessionValue<partition::SessionSchedule>(
        &session, partition::scheduleSessionKey(protectedUses.graph)).schedule;
    require(protectedSchedule.copies.empty(), "Phase-shared and repeated guard/data uses must be preserved");
}

void testEventConeCopies()
{
    const auto pack = [](EventFixture& f, std::string_view boundary, std::string_view epsilon = "-epsilon=1",
                         std::string_view groups = "-cache-groups=1") {
        const std::string_view mode[]{"-partition-mode=event-two-layer", groups, "-group-cores=1"};
        f.runPass("grhsim-partition-cones", mode);
        f.pass("grhsim-partition-coarsen");
        const std::string_view merge[]{epsilon, "-capacity=1", boundary};
        f.runPass("grhsim-partition-merge", merge);
        f.runPass("grhsim-partition-verify-events", {});
        return partition::readSchedule(f.graph);
    };
    EventFixture f;
    f.declareRegister("second");
    f.declareRegister("third");
    const auto inner = f.invert("inner", f.data);
    const auto outer = f.add(grh::op::bitXor, "outer", {f.value(inner), f.input("rhs")});
    const auto source = f.value(outer);
    f.write("first", "reg", f.clk, f.enable, source);
    const auto second = f.write("second_write", "second", f.rst, f.enable, source);
    const auto third = f.write("third_write", "third", f.rst, f.enable, source);
    require(pack(f, "-boundary-cost=4").copies.empty(), "Price the entire private cone at the strict boundary");
    const auto schedule = pack(f, "-boundary-cost=5");
    const auto replica = f.graph.opOperands(second)[2];
    require(schedule.copies.size() == 2 && replica == f.graph.opOperands(third)[2] && replica != source &&
            f.graph.opOperands(f.graph.valueDef(replica))[0] != f.value(inner) &&
            ownerOf(schedule, f.graph.valueDef(replica)) == ownerOf(schedule, third),
            "One A2 writer group must reuse a private copy of both producer levels");

    EventFixture ordinary;
    ordinary.declareRegister("peer");
    const auto common = ordinary.invert("common", ordinary.data);
    const auto a = ordinary.invert("a", ordinary.value(common));
    const auto b = ordinary.invert("b", ordinary.value(common));
    ordinary.write("first", "reg", ordinary.clk, ordinary.enable, ordinary.value(a));
    ordinary.write("peer_write", "peer", ordinary.rst, ordinary.enable, ordinary.value(b));
    const auto split = pack(ordinary, "-boundary-cost=8");
    require(split.copies.size() == 1 && ordinary.graph.opOperands(a)[0] != ordinary.graph.opOperands(b)[0],
            "An ordinary pure reader in a different domain should receive a local producer");

    // Exercise both the direct lookup and the indexed high-fanout lookup.
    // Only a destination already reading the shared input may receive a copy.
    for (const int fanout : {4, 80}) {
        for (const bool present : {false, true}) {
            EventFixture wide;
            wide.declareRegister("peer");
            const auto mask = wide.value(wide.invert("mask", wide.data));
            const auto candidate = wide.invert("candidate", mask);
            wide.write("first", "reg", wide.clk, wide.enable, wide.value(candidate));
            const auto peer = wide.write("peer_write", "peer", wide.rst, present ? mask : wide.enable,
                                         wide.value(candidate));
            for (int i = 0; i < fanout; ++i) {
                const auto name = "extra" + std::to_string(i);
                wide.declareRegister(name);
                wide.write(name + "_write", name, wide.clk, wide.enable, mask);
            }
            pack(wide, "-boundary-cost=8");
            const auto changed = wide.graph.opOperands(peer)[2] != wide.value(candidate);
            require(changed == present, "Shared input lookup changed copy eligibility");
        }
    }

    EventFixture state;
    state.declareRegister("peer");
    const auto read = state.read("state_read", "reg");
    const auto inverted = state.invert("inverted", state.value(read));
    state.write("first", "reg", state.clk, state.enable, state.value(inverted));
    state.write("peer_write", "peer", state.rst, state.enable, state.value(inverted));
    require(pack(state, "-boundary-cost=8").copies.empty(), "Keep a private state read behind its original boundary");

    EventFixture indexed;
    indexed.declareRegister("peer");
    const auto bank = indexed.add(grh::op::registerDecl, "bank", {}, false);
    grh::setStateLogicalType(indexed.graph, bank, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto index = indexed.add(grh::op::constant, "index", {});
    indexed.graph.setAttr(index, "constValue", std::string("1'b1"));
    const auto slot = indexed.add(grh::op::registerReadArrayPort, "slot", {indexed.value(index)});
    indexed.graph.setAttr(slot, "regSymbol", std::string("bank"));
    const auto update = indexed.invert("update", indexed.value(slot));
    const auto snapshot = indexed.invert("snapshot", indexed.value(slot));
    indexed.write("update_out", "reg", indexed.clk, indexed.enable, indexed.value(update));
    indexed.write("snapshot_out", "peer", indexed.rst, indexed.enable, indexed.value(snapshot));
    const auto overwrite = indexed.add(sim::op::registerWriteArrayPort, "overwrite",
        {indexed.value(indexed.clk), indexed.enable, indexed.value(index), indexed.data}, false);
    indexed.graph.setAttr(overwrite, "regSymbol", std::string("bank"));
    indexed.graph.setAttr(overwrite, "writerOrder", int64_t{0});
    const auto indexedSchedule = pack(indexed, "-boundary-cost=8", "-epsilon=0.000001");
    require(indexedSchedule.copies.size() == 1 && indexedSchedule.copies.front().original == slot &&
            indexed.graph.opOperands(update).front() != indexed.graph.opOperands(snapshot).front(),
            "Each gated cone must have its own fixed-index read");
    const auto position = [&](OperationId op) {
        return std::ranges::find(indexedSchedule.compute, ownerOf(indexedSchedule, op));
    };
    for (const auto consumer : {update, snapshot}) {
        const auto reader = indexed.graph.valueDef(indexed.graph.opOperands(consumer).front());
        const auto& members = indexedSchedule.nodes.at(ownerOf(indexedSchedule, reader)).members;
        const bool beforeWrite = position(reader) == position(overwrite)
            ? std::ranges::find(members, reader) < std::ranges::find(members, overwrite)
            : position(reader) < position(overwrite);
        require(ownerOf(indexedSchedule, reader) == ownerOf(indexedSchedule, consumer) && beforeWrite,
                "A cloned old-value read must stay with its consumer and precede the state write");
    }

    for (const auto groups : {"-cache-groups=1", "-cache-groups=2"}) {
        EventFixture scalar;
        scalar.declareRegister("peer");
        const auto sharedRead = scalar.read("shared_scalar_read", "reg");
        const auto scalarUpdate = scalar.invert("scalar_update", scalar.value(sharedRead));
        const auto scalarSnapshot = scalar.invert("scalar_snapshot", scalar.value(sharedRead));
        scalar.write("scalar_write_a", "reg", scalar.clk, scalar.enable, scalar.value(scalarUpdate));
        scalar.write("scalar_write_b", "peer", scalar.rst, scalar.enable, scalar.value(scalarSnapshot));
        const auto scalarSchedule = pack(scalar, "-boundary-cost=8", "-epsilon=0.000001", groups);
        const auto localizedRead = scalar.graph.valueDef(scalar.graph.opOperands(scalarSnapshot).front());
        require(std::ranges::count_if(scalarSchedule.copies, [&](const partition::Copy& copy) {
                    return copy.original == sharedRead;
                }) == 1 &&
                scalar.graph.opKind(localizedRead) == grh::op::registerReadPort &&
                ownerOf(scalarSchedule, localizedRead) == ownerOf(scalarSchedule, scalarSnapshot),
                "A narrow scalar state read shared across write domains must be localized once");
    }

    for (int readers = 2; readers <= 9; ++readers) {
        EventFixture multi;
        const auto load = multi.read("load", "reg");
        for (int i = 0; i < readers; ++i) {
            const auto id = std::to_string(i);
            multi.declareRegister("r" + id);
            const auto gate = multi.edge("edge" + id, multi.input("clock" + id));
            multi.write("w" + id, "r" + id, gate, multi.enable, multi.value(load));
        }
        const auto packed = pack(multi, "-boundary-cost=8", "-epsilon=0.000001");
        require(packed.copies.size() == (readers <= 8 ? std::size_t(readers - 1) : 0),
                "A zero remaining budget must only exempt up to seven local read copies");

        EventFixture masked;
        const auto shared = masked.value(masked.read("load", "reg"));
        std::vector<OperationId> writes;
        for (int i = 0; i < readers; ++i) {
            const auto id = std::to_string(i);
            const auto array = masked.add(grh::op::registerDecl, "bank" + id, {}, false);
            grh::setStateLogicalType(masked.graph, array, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
            const auto fire = masked.value(masked.edge("edge" + id, masked.input("clock" + id)));
            const auto write = masked.add(sim::op::registerWriteArrayMaskPort, "write" + id,
                                          {fire, shared, shared, shared, shared}, false);
            masked.graph.setAttr(write, "regSymbol", "bank" + id);
            masked.graph.setAttr(write, "writerOrder", int64_t{0});
            writes.push_back(write);
        }
        const auto localized = pack(masked, "-boundary-cost=8", "-epsilon=0.000001");
        std::vector<ValueId> roots;
        for (const auto write : writes) {
            const auto args = masked.graph.opOperands(write);
            require(args[1] == args[2] && args[1] == args[3] && args[1] == args[4],
                    "One writer needs the same copy for its enable, index, data and mask");
            if (std::ranges::find(roots, args[1]) == roots.end())
                roots.push_back(args[1]);
        }
        require(roots.size() == (readers <= 8 ? writes.size() : 1) && localized.copies.size() + 1 == roots.size() &&
                std::ranges::find(roots, shared) != roots.end(), "Local read budget must count destinations, not slots");
    }

    EventFixture slots;
    slots.declareRegister("partner");
    const auto bankOp = slots.add(grh::op::registerDecl, "mem", {}, false);
    grh::setStateLogicalType(slots.graph, bankOp, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto root = slots.value(slots.read("load", "reg"));
    const auto arrayWrite = slots.add(sim::op::registerWriteArrayMaskPort, "arrayWrite",
        {slots.value(slots.clk), root, root, slots.data, root}, false);
    slots.graph.setAttr(arrayWrite, "regSymbol", std::string("mem"));
    slots.graph.setAttr(arrayWrite, "writerOrder", int64_t{0});
    const auto paired = slots.write("paired", "partner", slots.clk, root, slots.data);
    for (const auto op : {arrayWrite, paired}) slots.graph.setAttr(op, simplify::writeGroupAttr, int64_t{7});
    const auto other = slots.write("other", "reg", slots.rst, root, root);
    const auto splitSlots = pack(slots, "-boundary-cost=8", "-epsilon=0.000001");
    const auto args = slots.graph.opOperands(arrayWrite);
    const auto peer = slots.graph.opOperands(other);
    require(args[1] == args[2] && args[1] == args[4] && args[1] == slots.graph.opOperands(paired)[1] &&
            peer[1] == peer[2] && peer[1] != args[1] && splitSlots.copies.size() == 1 &&
            ownerOf(splitSlots, paired) == ownerOf(splitSlots, arrayWrite) &&
            partition::planGuardedWrites(slots.graph, splitSlots.nodes.at(ownerOf(splitSlots, arrayWrite)), {}, true)
                .runs.size() == 1, "One read must serve enable, index and mask without splitting the shared guard");

    EventFixture top;
    const auto sharedTop = top.value(top.read("top_read", "reg"));
    const auto gated = top.write("gated", "reg", top.clk, sharedTop, top.data);
    for (int i = 0; i < 2; ++i) {
        const auto id = std::to_string(i);
        const auto inv = top.invert("invert" + id, sharedTop);
        grh::setStateLogicalType(top.graph, top.add(grh::op::latch, "q" + id, {}, false), top.bit);
        const auto latch = top.add(sim::op::latchWritePort, "update" + id,
                                   {i ? top.data : top.enable, top.value(inv)}, false);
        top.graph.setAttr(latch, "latchSymbol", "q" + id);
        top.graph.setAttr(latch, "writerOrder", int64_t{0});
    }
    const auto splitTop = pack(top, "-boundary-cost=8", "-epsilon=0.000001");
    require(splitTop.copies.size() == 2 && top.graph.opOperands(gated)[1] !=
            top.graph.opOperands(top.graph.findOperation("invert0"))[0],
            "Two Top readers and a gated writer must each own a private load");

    EventFixture sameGate;
    const auto table = sameGate.add(grh::op::registerDecl, "table", {}, false);
    grh::setStateLogicalType(sameGate.graph, table, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto one = sameGate.add(grh::op::constant, "one", {});
    sameGate.graph.setAttr(one, "constValue", std::string("1'b1"));
    const auto alias = sameGate.add(grh::op::assign, "alias", {sameGate.value(one)});
    const auto old = sameGate.add(grh::op::registerReadArrayPort, "old", {sameGate.value(alias)});
    sameGate.graph.setAttr(old, "regSymbol", std::string("table"));
    const auto keep = sameGate.invert("keep", sameGate.value(old));
    sameGate.write("update", "reg", sameGate.clk, sameGate.value(alias), sameGate.value(keep));
    const auto save = sameGate.add(sim::op::registerWriteArrayPort, "save",
        {sameGate.value(sameGate.clk), sameGate.enable, sameGate.data, sameGate.value(old)}, false);
    sameGate.graph.setAttr(save, "regSymbol", std::string("table"));
    sameGate.graph.setAttr(save, "writerOrder", int64_t{0});
    const auto local = pack(sameGate, "-boundary-cost=8");
    const auto copied = sameGate.graph.valueDef(sameGate.graph.opOperands(save).back());
    require(copied != old && sameGate.graph.opKind(copied) == grh::op::registerReadArrayPort &&
            ownerOf(local, copied) == ownerOf(local, save) && ownerOf(local, old) == ownerOf(local, keep),
            "Separate update and snapshot nodes on one edge must use local fixed-offset reads");

    EventFixture dynamic;
    dynamic.declareRegister("peer");
    const auto array = dynamic.add(grh::op::registerDecl, "bank", {}, false);
    grh::setStateLogicalType(dynamic.graph, array, {ValueType::Logic, 2, false, LogicDomain::TwoState, {2}});
    const auto variable = dynamic.add(grh::op::registerReadArrayPort, "variable", {dynamic.data});
    dynamic.graph.setAttr(variable, "regSymbol", std::string("bank"));
    dynamic.write("first", "reg", dynamic.clk, dynamic.enable, dynamic.value(variable));
    dynamic.write("second", "peer", dynamic.rst, dynamic.enable, dynamic.value(variable));
    require(pack(dynamic, "-boundary-cost=8").copies.empty(), "Do not duplicate a dynamic array read");
}

void testEventTwoLayerWriteGroups()
{
    {
        EventPackingProfile aligned;
        const auto clear = aligned.enable;
        const auto reset = aligned.secondEnable;
        const auto set = aligned.input("set");
        aligned.write("clear_a", "reg", aligned.clk, clear, aligned.data, 0);
        aligned.write("reset_a", "reg", aligned.clk, reset, aligned.data, 1);
        const auto first = aligned.write("set_b", "second", aligned.clk, set, aligned.data, 0);
        aligned.write("clear_b", "second", aligned.clk, clear, aligned.data, 1);
        aligned.write("reset_b", "second", aligned.clk, reset, aligned.data, 2);
        auto schedule = aligned.pack({}, 15, true, 8, 100, false, true);
        const auto& box = schedule.nodes.at(ownerOf(schedule, first));
        const auto guards = partition::planGuardedWrites(aligned.graph, box, {}, true);
        require(box.members.size() == 5 && box.members.front() == first && guards.runs.size() == 2 &&
                guards.runs[0].enable == clear && guards.runs[0].begin == 1 && guards.runs[0].end == 3 &&
                guards.runs[1].enable == reset && guards.runs[1].begin == 3 && guards.runs[1].end == 5,
                "Two- and three-write states must align their clear and reset guards in priority order");
        partition::orderGraph(aligned.graph, schedule, 1);
        const auto local = partition::buildLocalPlan(aligned.graph, schedule, {}, 1);
        for (const bool counts : {false, true}) {
            const auto shape = partition::planShape(aligned.design, aligned.graph, schedule, 1, 64, counts, &local,
                                                     true, false, true, true, false, 64);
            const auto& body = shape.nodes.at(ownerOf(schedule, first));
            require(partition::verifyShape(aligned.graph, schedule, shape, 1, &local).empty(),
                    "A guarded write tail must retain both ordered state publications");
            if (!counts) {
                require(body.front().code.starts_with("if (") && countText(body.front().code, " | ") == 2 &&
                        body.back().code == "}\n" && body[body.size() - 2].commitWrite &&
                        std::ranges::count_if(body, [](const auto& statement) { return bool(statement.commitWrite); }) == 2,
                        "All distinct enables must guard candidate loads, updates and commits together");
            } else {
                require(!body.front().code.starts_with("if (") || body.front().code.find(" | ") == std::string::npos,
                        "Dynamic counts cannot skip the ordered ports");
            }
        }
    }
    EventFixture f;
    f.declareRegister("b");
    f.declareRegister("c");
    const auto alternateGuard = f.input("alternate_guard");
    const auto clockAlias = f.add(grh::op::assign, "clock_alias", {f.graph.opOperands(f.clk).front()});
    const auto sameClock = f.edge("same_clock", f.value(clockAlias));
    const auto later = f.write("a_late", "reg", f.clk, alternateGuard, f.data, 1);
    const auto earlier = f.write("a_early", "reg", sameClock, f.enable, f.data, 0);
    const auto guardAlias = f.add(grh::op::assign, "guard_alias", {f.enable});
    const auto writeB = f.write("write_b", "b", f.clk, f.enable, f.data);
    const auto writeC = f.write("write_c", "c", sameClock, f.value(guardAlias), f.data);

    const auto schedule = runEventTwoLayerPartition(f);
    const auto sameStateBox = ownerOf(schedule, earlier);
    const auto sameGuardBox = ownerOf(schedule, writeB);
    require(schedule.nodes[sameStateBox].members == std::vector{earlier, later},
            "Same-state writes must share a node in writerOrder despite having different guards");
    require(sameStateBox != sameGuardBox && sameGuardBox == ownerOf(schedule, writeC),
            "Homogeneous guards must group across states without merging a mixed-guard node");
    requireBoxEvent(schedule, earlier, EventKind::Gate, {f.clk});
    requireBoxEvent(schedule, writeC, EventKind::Gate, {f.clk});
    const auto local = partition::buildLocalPlan(f.graph, schedule, {}, 1);
    const auto shape = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &local,
                                            true, false, true, true, false, 64);
    const auto& writes = shape.nodes.at(sameStateBox);
    require(partition::verifyShape(f.graph, schedule, shape, 1, &local).empty() &&
            writes.front().code.starts_with("if (") && countText(writes.front().code, " | ") == 1 &&
            writes.back().code == "}\n" && writes[writes.size() - 2].commitWrite,
            "A single ordered multi-port register must skip both disabled writes together");

    const auto checkGuardLimit = [](const char* limit, std::size_t maximum) {
        const TestGeneration setting{"-gen-partition-max-guard-group-states=" + std::string(limit)};
        EventFixture bounded;
        constexpr std::size_t states = 70;
        for (std::size_t i = 0; i < states; ++i) {
            const auto name = "guard_state_" + std::to_string(i);
            bounded.declareRegister(name);
            bounded.write("guard_write_" + std::to_string(i), name,
                          bounded.clk, bounded.enable, bounded.data);
        }
        const auto schedule = runEventTwoLayerPartition(bounded);
        std::vector<uint8_t> seen(states);
        std::size_t writeNodes = 0;
        std::size_t largestGuardGroup = 0;
        for (const auto& node : schedule.nodes) {
            std::unordered_set<std::string> members;
            for (const auto operation : node.members) {
                if (!sim::isWriter(bounded.graph.opKind(operation))) continue;
                const auto state = readAttribute<std::string>(bounded.graph, operation, "regSymbol").value();
                if (state.starts_with("guard_state_")) {
                    members.insert(state);
                    const auto index = static_cast<std::size_t>(std::stoull(state.substr(12)));
                    seen.at(index) = true;
                }
            }
            if (!members.empty()) {
                ++writeNodes;
                largestGuardGroup = std::max(largestGuardGroup, members.size());
            }
        }
        require(std::ranges::all_of(seen, [](uint8_t value) { return value != 0; }) &&
                writeNodes >= (maximum == states ? 1 : (states + maximum - 1) / maximum) &&
                largestGuardGroup <= maximum,
                "Cross-state same_guard aggregation must honor its configured state limit");
    };
    checkGuardLimit("16", 16);
    checkGuardLimit("32", 32);
    checkGuardLimit("64", 64);
    checkGuardLimit("0", 70);
}

void testGsimByteBudgetsAndDynamicCounts()
{
    const partition::SkeletonOptions defaults;
    require(defaults.gsimByteNodeBudget == 32 * 1024 && defaults.gsimByteBatchBudget == 64 * 1024,
            "gsim-byte must default to 32 KiB per node and 64 KiB per batch");
    const auto makeModel = [](std::size_t nodeBudget, bool dynamicCounts) {
        EventFixture f;
        const auto data = f.invert("byte_compute", f.data);
        f.write("byte_write", f.clk, data);

        SessionStore session;
        buildScheduleForPlan(f.design, session, partition::PartitionMode::EventTwoLayer);
        runSchedulePass(f.design, session, "grhsim-partition-local");
        const auto counts = dynamicCounts ? "-dynamic-counts=1" : "-dynamic-counts=0";
        runSchedulePass(f.design, session, "grhsim-partition-shape",
                        {"-dispatch=gsim-byte", counts});
        runSchedulePass(f.design, session, "grhsim-partition-verify-plan");
        const auto nodeBudgetArg = "-gsim-byte-node-budget=" + std::to_string(nodeBudget);
        runSchedulePass(f.design, session, "grhsim-partition-skeleton",
                        {"-dispatch=gsim-byte", "-inline-limits=1", counts, nodeBudgetArg,
                         "-gsim-byte-batch-budget=65536"});
        const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
            &session, transform::event_staged::planSessionKey(f.graph));
        require(plan.skeleton.has_value() && !plan.skeleton->functions.empty(),
                "gsim-byte skeleton generation must produce functions");
        const auto helpers = std::ranges::count_if(plan.skeleton->functions, [](const auto& function) {
            return function.name.starts_with("compute_node_");
        });
        bool hasDynamicChangeCount = false;
        for (const auto& function : plan.skeleton->functions)
            for (const auto& statement : function.statements)
                hasDynamicChangeCount |= statement.code.find("grh_count_changed") != std::string::npos;
        return std::pair{helpers, hasDynamicChangeCount};
    };

    const auto smallBudget = makeModel(1, false);
    const auto largeBudget = makeModel(16384, false);
    require(smallBudget.first > largeBudget.first,
            "A larger gsim-byte node budget must inline more unsegmented boxes");
    const auto counted = makeModel(1, true);
    require(counted.second, "gsim-byte dynamic counting must retain per-node change counts");
}

void testEventTwoLayerPrivateCones()
{
    EventFixture f;
    f.declareRegister("b");
    const auto selfRead = f.read("read_a_for_a", "reg");
    const auto selfData = f.invert("update_a", f.value(selfRead));
    const auto writeA = f.write("write_a", f.clk, selfData);
    const auto externalRead = f.read("read_a_for_b", "reg");
    const auto intermediate = f.invert("intermediate_b", f.value(externalRead));
    const auto externalData = f.add(grh::op::bitXor, "update_b", {f.value(intermediate), f.data});
    const auto writeB = f.write("write_b", "b", f.clk, f.input("enable_b"), f.value(externalData));
    const auto deadRead = f.read("dead_read", "reg");
    const auto deadCalc = f.add(grh::op::bitOr, "dead_calc", {f.value(deadRead), f.value(selfData)});

    const auto schedule = runEventTwoLayerPartition(f);
    const auto selfBox = ownerOf(schedule, writeA);
    const auto externalBox = ownerOf(schedule, externalData);
    const auto externalWriteBox = ownerOf(schedule, writeB);
    require(schedule.nodes[selfBox].members == std::vector{selfRead, selfData, writeA},
            "The private self-read cone must be absorbed in read, compute, write order");
    require(schedule.nodes[externalBox].members == std::vector{externalRead, intermediate, externalData} &&
            schedule.nodes[externalWriteBox].members == std::vector{writeB},
            "The entire private cone that reads another state belongs to an expression node");
    const auto position = [&](auto box) { return std::ranges::find(schedule.compute, box); };
    require(position(externalBox) < position(selfBox) && position(externalBox) < position(externalWriteBox),
            "The read-before-write and data edges must both leave the external expression node");
    const auto state = std::ranges::find(schedule.states, f.graph.findOperation("reg"), &partition::State::declaration);
    require(state != schedule.states.end() && std::ranges::is_permutation(state->readers, std::vector{selfBox, externalBox}),
            "Only live boxes that read the state belong in its activation set");
    requireUnscheduled(schedule, deadRead);
    requireUnscheduled(schedule, deadCalc);

    const auto checkpoint = StoreJson().storeToString(f.design);
    require(checkpoint.has_value(), "Cannot store the event-two-layer checkpoint");
    auto reloaded = LoadJson().load(*checkpoint);
    const auto& graph = *reloaded.findGraph("top");
    const auto restored = partition::readSchedule(graph);
    require(restored.partitionMode == schedule.partitionMode && restored.compute == schedule.compute &&
            restored.semanticOwners == schedule.semanticOwners, "Checkpoint round trip changed semantic ownership");
    requireBoxEvent(restored, graph.findOperation("update_b"), EventKind::Gate, {graph.findOperation("posedge_clk")});
    const auto verification = partition::verifyScheduleEvents(graph, restored);
    require(verification.hasSemanticOwnership && std::ranges::all_of(verification.counts, [](auto n) { return n == 0; }),
            "The reloaded event-two-layer checkpoint must pass every event verification check");
}

void testEventTwoLayerReconvergence()
{
    for (const bool exportLeft : {false, true}) {
        EventFixture f;
        f.declareRegister("b");
        const auto read = f.read("read_a", "reg");
        const auto fork = f.add(grh::op::bitXor, "fork", {f.value(read), f.data});
        const auto left = f.add(grh::op::bitAnd, "left", {f.value(fork), f.value(fork)});
        const auto right = f.invert("right", f.value(fork));
        const auto join = f.add(grh::op::bitOr, "join", {f.value(left), f.value(right)});
        const auto privateRead = f.read("private_read_a", "reg");
        const auto update = f.add(grh::op::bitXor, "update", {f.value(join), f.value(privateRead)});
        const auto write = f.write("write_b", "b", f.clk, f.enable, f.value(update));
        if (exportLeft)
            f.graph.bindOutputPort("tap", f.value(left));

        const auto schedule = runEventTwoLayerPartition(f);
        const auto joinBox = ownerOf(schedule, join);
        require(joinBox != ownerOf(schedule, write) && joinBox == ownerOf(schedule, right) &&
                joinBox == ownerOf(schedule, privateRead) && joinBox == ownerOf(schedule, update),
                "The private branch must belong to the write's external expression result");
        require(ownerOf(schedule, fork) == joinBox && ownerOf(schedule, left) == joinBox &&
                ownerOf(schedule, read) == joinBox,
                "Branches and repeated uses must follow the Compute result even with Output-local uses");
        if (exportLeft) {
            require(std::ranges::find(schedule.cones.output, left) != schedule.cones.output.end() &&
                    std::ranges::find(schedule.cones.visible, f.value(left)) == schedule.cones.visible.end() &&
                    std::ranges::none_of(schedule.boundaries, [&](const auto& boundary) {
                        return boundary.value == f.value(left) && boundary.output;
                    }), "An Output-local branch must be evaluated after convergence without a publication");
        }
        requireBoxEvent(schedule, join, EventKind::Gate, {f.clk});
    }
}

void testImmediateTaskGroup()
{
    EventFixture f;
    const auto arg = f.invert("arg", f.data);
    const auto first = f.task("print_first", "$display", f.clk, arg, true);
    const auto second = f.task("then_finish", "$finish", f.clk, arg, true);
    const auto schedule = runEventTwoLayerPartition(f);
    const auto firstBox = ownerOf(schedule, first);
    const auto shape = partition::planShape(f.design, f.graph, schedule, 1);
    const auto& statements = shape.nodes[firstBox];
    const auto call = std::ranges::find(statements, first, &emit::Statement::operation);
    require(call != statements.end() && partition::verifyShape(f.graph, schedule, shape, 1).empty(),
            "Task group failed shape verification");
    if (!detail::firrtlProvenanceEnabled()) {
        const auto& code = call->code;
        require(call->additionalOperations == std::vector{second} &&
                countText(code, "gnu::cold") == 1 && countText(code, "setActive(") == 1 &&
                code.find("task(\"display\"") < code.find("task(\"finish\"") &&
                code.find("task(\"finish\"") < code.find("setActive("),
                "Grouped task ordering or reactivation changed: " + code);
    } else {
        require(std::ranges::find(statements, second, &emit::Statement::operation) != statements.end(),
                "Provenance needs both scheduled task sites");
    }
}

void testEventTwoLayerCalls()
{
    testImmediateTaskGroup();
    EventFixture f;
    const auto arg = f.invert("arg", f.data);
    const auto first = f.task("first", "$display", f.clk, arg, true);
    const auto second = f.task("second", "$display", f.clk, arg, true);
    const auto other = f.task("other_condition", "$display", f.clk, arg, true);
    f.graph.replaceOperand(other, 1, f.input("other_enable"));
    const auto last = f.task("last", "$display", f.clk, arg, true);
    const auto sample = f.add(sim::op::systemFunction, "sample", {f.value(arg)});
    f.graph.setAttr(sample, "name", std::string("urandom_range"));
    f.graph.setAttr(sample, "effect", std::string("sample"));
    const auto external = f.add(sim::op::systemFunction, "external", {f.value(sample)});
    f.graph.setAttr(external, "name", std::string("fopen"));
    f.graph.setAttr(external, "effect", std::string("external"));

    const auto schedule = runEventTwoLayerPartition(f);
    const auto firstBox = ownerOf(schedule, first);
    const auto otherBox = ownerOf(schedule, other);
    const auto lastBox = ownerOf(schedule, last);
    require(firstBox == ownerOf(schedule, second) && firstBox != otherBox &&
            otherBox != lastBox && firstBox != lastBox,
            "Only adjacent calls with the same event and condition may share a semantic node");
    for (const auto function : {sample, external}) {
        require(schedule.nodes[ownerOf(schedule, function)].members == std::vector{function},
                "Each sample and external system function must preserve its own node");
        requireBoxEvent(schedule, function, EventKind::Top);
    }
}

void testEventTwoLayerDecodeFamily()
{
    for (const bool oneRow : {false, true}) {
        EventFixture f;
        const LogicalType indexType{ValueType::Logic, 3, false, LogicDomain::TwoState, {}};
        const auto index = f.graph.createValue(f.graph.internSymbol("index"), indexType);
        f.graph.bindInputPort("index", index);
        std::vector<OperationId> rows;
        for (std::size_t i = 0; i < partition::minDecodeRows; ++i) {
            const auto name = std::to_string(i);
            const auto literal = f.add(grh::op::constant, "literal_" + name, {}, false);
            const auto value = f.graph.createTemporaryValue(indexType);
            f.graph.addResult(literal, value);
            f.graph.setAttr(literal, "constValue", "3'd" + name);
            rows.push_back(f.add(grh::op::eq, "row_" + name, {index, value}));
        }
        const auto selected = oneRow ? rows.front() :
            f.add(grh::op::bitOr, "selected", {f.value(rows.front()), f.value(rows.back())});
        const auto write = f.write("write", f.clk, selected);
        f.pass("grhsim-partition-decode");
        require(partition::readDecodeFamilies(f.graph).size() == 1, "The fixture must annotate a decode family");

        SessionStore session;
        buildScheduleForPlan(f.design, session, partition::PartitionMode::EventTwoLayer);
        const auto& schedule = prepareVerifiedSchedule(f.design, session);
        const auto decodeBox = ownerOf(schedule, rows.front());
        const auto expected = oneRow ? std::vector{rows.front()} : std::vector{rows.front(), rows.back()};
        require(schedule.decodeFamilies.size() == 1 && schedule.nodes[decodeBox].decodeFamilies == std::vector<std::size_t>{0} &&
                schedule.decodeFamilies[0].rows.size() == expected.size() &&
                decodeBox != ownerOf(schedule, write) &&
                std::ranges::is_permutation(schedule.nodes[decodeBox].members, expected),
                "The scheduled decoder rows must share one intact semantic node");
        requireBoxEvent(schedule, rows.front(), EventKind::Gate, {f.clk});
        for (std::size_t i = 1; i + (oneRow ? 0 : 1) < rows.size(); ++i)
            requireUnscheduled(schedule, rows[i]);

        const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
            &session, transform::event_staged::planSessionKey(f.graph));
        auto brokenDecode = plan.shape.value();
        brokenDecode.decodeFamilies.front().node = schedule.nodes.size();
        const auto decodeIssues = partition::verifyShape(f.graph, schedule, brokenDecode, 1, &*plan.local);
        require(std::ranges::any_of(decodeIssues, [](const auto& issue) {
                    return issue.find("Incomplete decoder shape") != std::string::npos;
                }), "verifyShape accepted a decoder shape mapped outside its scheduled node");
        auto bytes = partition::planShape(f.design, f.graph, schedule, 1, 64, false, &*plan.local,
                                          true, false, true, true, false, std::nullopt, true);
        const auto issues = partition::verifyShape(f.graph, schedule, bytes, 1, &*plan.local);
        require(issues.empty(), issues.empty() ? "" : issues.front());
        auto& body = bytes.nodes[decodeBox];
        const auto statement = std::ranges::find_if(body, [](const auto& s) { return s.decodeFamily.has_value(); });
        require(statement != body.end(), "No decoder statement in byte dispatch");
        auto& code = statement->code;
        const auto wake = code.find("for (const auto& word : readers) {\n");
        const auto remember = code.find("previous = selected;\n");
        require(wake != code.npos && remember != code.npos && wake < remember,
                "Equal forward rows must publish once after updating the selection");
        const auto valid = code;
        const auto reject = [&] {
            const auto errors = partition::verifyShape(f.graph, schedule, bytes, 1, &*plan.local);
            require(std::ranges::any_of(errors, [](const auto& error) {
                return error.find("Invalid selection, storage or activity code") != std::string::npos;
            }), "Accepted corrupted decoder notification");
            code = valid;
        };
        const auto table = code.find("static constexpr ActivityWord readers[] = {\n");
        require(table != code.npos, "Missing shared decoder readers");
        code.insert(code.find('\n', table) + 1, "{0, 0},\n");
        reject();
        code.erase(wake, remember - wake);
        reject();
        const auto publish = code.find("if (previous != 0) publish(");
        require(publish != code.npos && publish < wake, "Wrong decoder publication order");
        code.insert(publish, valid.substr(wake, remember - wake));
        code.erase(remember, remember - wake);
        reject();
        code.insert(code.find("const auto publish = "), valid.substr(wake, remember - wake));
        reject();
    }
}

void testEventTwoLayerNbaSuffix()
{
    EventFixture f;
    const auto early = f.write("early", "reg", f.clk, f.enable, f.data, 0);
    const auto selfRead = f.read("self_read", "reg");
    const auto update = f.invert("update", f.value(selfRead));
    const auto late = f.write("late", "reg", f.rst, f.enable, f.value(update), 1);

    const auto schedule = runEventTwoLayerPartition(f);
    const auto earlyBox = ownerOf(schedule, early);
    const auto updateBox = ownerOf(schedule, update);
    require(schedule.states.size() == 1 && schedule.states.front().writers == std::vector{earlyBox} &&
            schedule.states.front().nba == std::vector{late},
            "Breaking the read-before-write cycle must peel only the later writer to NBA");
    require(schedule.nodes[updateBox].members == std::vector{selfRead, update} &&
            std::ranges::find(schedule.compute, updateBox) < std::ranges::find(schedule.compute, earlyBox),
            "The peeled writer's expression must read the state before its remaining Compute writer");
    requireBoxEvent(schedule, early, EventKind::Gate, {f.clk});
    requireBoxEvent(schedule, update, EventKind::Gate, {f.rst});
}

void testEventTwoLayerIndependentCycles()
{
    EventFixture f;
    f.declareRegister("independent");
    const auto independent = f.write("unrelated", "independent", f.clk, f.enable, f.data);
    std::vector<OperationId> lateWrites;
    for (int i = 0; i < 8; ++i) {
        const auto suffix = std::to_string(i);
        const auto state = "state_" + suffix;
        f.declareRegister(state);
        const auto enable = f.input("enable_" + suffix);
        f.write("early_" + suffix, state, f.clk, enable, f.data, 0);
        const auto old = f.read("old_" + suffix, state);
        const auto update = f.invert("update_" + suffix, f.value(old));
        lateWrites.push_back(f.write("late_" + suffix, state, f.rst, enable, f.value(update), 1));
    }

    const auto schedule = runEventTwoLayerPartition(f);
    for (const auto late : lateWrites) {
        require(std::ranges::any_of(schedule.states, [&](const auto& state) {
            return state.nba == std::vector{late} && state.writers.size() == 1;
        }), "Each feedback cycle must move only its last writer to NBA");
    }
    requireBoxEvent(schedule, independent, EventKind::Gate, {f.clk});
}

void testEventConstantBoundary()
{
    EventFixture f;
    f.declareRegister("peer");
    const auto one = f.add(grh::op::constant, "fixed_bit", {});
    f.graph.setAttr(one, "constValue", std::string("1'h1"));
    f.write("first", "reg", f.clk, f.enable, f.value(one));
    f.write("second", "peer", f.rst, f.enable, f.value(one));
    SessionStore session;
    buildScheduleForPlan(f.design, session, partition::PartitionMode::EventTwoLayer);
    const auto& schedule = prepareVerifiedSchedule(f.design, session);
    const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
        &session, transform::event_staged::planSessionKey(f.graph));
    auto shape = *plan.shape;
    const auto init = std::ranges::find(shape.initialize, f.value(one), &emit::Statement::servedValue);
    require(init != shape.initialize.end() && init->code.ends_with(" = 0x1ULL;\n"),
            "A constant shared by two clock domains needs one initialized cell");
    const auto clear = init->code.substr(0, init->code.find('[')) + ".fill({});\n";
    const auto reset = std::ranges::find(shape.initialize, clear, &emit::Statement::code);
    require(reset < init, "The pool reset must precede the constant write");
    std::iter_swap(reset, init);
    const auto reordered = partition::verifyShape(f.graph, schedule, shape, 1, &*plan.local);
    require(std::ranges::find(reordered, "Incorrect constant boundary initialization") != reordered.end(),
            "Plan verification missed a pool reset overwriting an initialized constant");
    std::iter_swap(reset, init);
    init->code.replace(init->code.find("0x1ULL"), 6, "0x0ULL");
    const auto issues = partition::verifyShape(f.graph, schedule, shape, 1, &*plan.local);
    require(std::ranges::find(issues, "Incorrect constant boundary initialization") != issues.end(),
            "Plan verification missed a corrupted constant initializer");
}

void testEventTwoLayerInheritedDetectorShape()
{
    EventFixture f;
    auto& graph = f.graph;
    const auto early = f.write("early", "reg", f.clk, f.enable, f.data, 0);
    const auto read = f.read("read_for_late", "reg");
    const auto update = f.invert("update_for_late", f.value(read));
    const auto resetAlias = f.add(grh::op::assign, "reset_alias", {graph.opOperands(f.rst).front()});
    const auto resetEdge = f.edge("reset_alias_edge", f.value(resetAlias));
    const auto otherEdge = f.edge("other_edge", f.input("other_reset"));
    const auto fire = f.add(grh::op::bitOr, "late_fire", {f.value(otherEdge), f.value(resetEdge)});
    const auto late = f.write("late", "reg", fire, f.enable, f.value(update), 1);
    const auto one = f.add(grh::op::constant, "one", {});
    graph.setAttr(one, "constValue", std::string("1'h1"));
    const auto top = f.task("plain", "$display", one, f.invert("plain_arg", f.data), false);

    SessionStore session;
    buildScheduleForPlan(f.design, session, partition::PartitionMode::EventTwoLayer);
    const auto& schedule = prepareVerifiedSchedule(f.design, session);
    require(schedule.states.size() == 1 && schedule.states.front().nba == std::vector{late},
            "The detector fixture must put the late writer in NBA");
    const auto inherited = ownerOf(schedule, update);
    const auto topNode = ownerOf(schedule, top);
    require(schedule.nodes[inherited].members == std::vector{read, update},
            "The inherited gate must belong to a box with only combinational members");
    requireBoxEvent(schedule, update, EventKind::Gate, {f.rst, otherEdge});
    requireBoxEvent(schedule, top, EventKind::Top);
    require(graph.valueUsers(f.value(f.rst)).empty(),
            "The canonical edge must have no direct SSA users in the fixture");

    const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
        &session, transform::event_staged::planSessionKey(graph));
    const auto& shape = plan.shape.value();
    const auto slotFor = [&](OperationId detector) -> const std::string& {
        const auto entry = std::ranges::find(shape.eventDetectorSlots, detector,
            &std::pair<OperationId, std::string>::first);
        require(entry != shape.eventDetectorSlots.end(), "A canonical detector lacks a persistent slot");
        const auto& slot = entry->second;
        const auto member = " " + slot.substr(0, slot.find('[')) + "{};";
        require(std::ranges::any_of(shape.members, [&](const auto& decl) { return decl.ends_with(member); }) &&
                activityStatement(shape.event, detector).find("\n" + slot + " = ") != std::string::npos,
                "The detector slot must be a model member written by its Event operation");
        return slot;
    };
    const auto clockGate = "(" + slotFor(f.clk) + " != 0)";
    const auto resetGate = "(" + slotFor(f.rst) + " != 0)";
    const auto otherGate = "(" + slotFor(otherEdge) + " != 0)";
    require(shape.eventDetectorSlots.size() == 3 && shape.nodeGates[ownerOf(schedule, early)] == clockGate &&
            shape.nodeGates[inherited] == resetGate + " || " + otherGate &&
            shape.nodeGates[topNode] == "true", "Shape must lower precisely the canonical detectors in sn_event order");

    auto legacyGates = schedule;
    legacyGates.nodes[inherited].gate = {f.clk};
    legacyGates.nodes[topNode].gate = {f.rst};
    const auto withLegacyGates = partition::planShape(f.design, graph, legacyGates, 1, 64, false, &*plan.local);
    require(withLegacyGates.nodeGates == shape.nodeGates, "Legacy node gates changed the event-two-layer Shape");

    const auto reject = [&](const partition::Schedule& candidateSchedule, const emit::Shape& candidateShape,
                            std::string_view diagnostic, std::string_view description) {
        const auto issues = partition::verifyShape(graph, candidateSchedule, candidateShape, 1, &*plan.local);
        require(std::ranges::any_of(issues, [&](const auto& issue) { return issue.find(diagnostic) != std::string::npos; }),
                "verifyShape accepted " + std::string(description));
    };
    constexpr std::string_view gateDiagnostic = "inconsistent sn_event gate";
    auto invalidSchedule = schedule;
    invalidSchedule.nodes[inherited].snEvent.reset();
    reject(invalidSchedule, shape, gateDiagnostic, "missing sn_event");
    invalidSchedule.nodes[inherited].snEvent = partition::Event{EventKind::Empty, {}};
    reject(invalidSchedule, shape, gateDiagnostic, "Empty sn_event");
    auto broken = shape;
    std::erase_if(broken.eventDetectorSlots, [&](const auto& entry) { return entry.first == f.rst; });
    reject(schedule, broken, "has no persistent Event slot", "missing inherited detector slot");
    broken = shape;
    auto& eventCode = std::ranges::find(broken.event, f.rst, &emit::Statement::operation)->code;
    const auto& resetSlot = slotFor(f.rst);
    eventCode.replace(eventCode.find("\n" + resetSlot + " = ") + 1, resetSlot.size(), "discarded_pulse");
    eventCode += "(void)" + resetSlot + ";\n";
    reject(schedule, broken, "persistent slot is not written by p_event", "a detector slot read without a write");
    broken = shape;
    broken.nodeGates[inherited] = otherGate + " || " + resetGate;
    reject(schedule, broken, gateDiagnostic, "a reordered inherited gate expression");
    broken = shape;
    broken.nodeGates[topNode] = clockGate;
    reject(schedule, broken, gateDiagnostic, "a detector gate on a Top box");
    std::cout << "R14 event Shape: inherited canonical slots, ordered gates, Event writes and 6 verifier mutations\n";

    broken = shape;
    const auto gateSlot = shape.activity.slots[inherited];
    broken.activity.topWordMask[gateSlot / emit::activityWordBits] |=
        std::uint64_t{1} << (gateSlot % emit::activityWordBits);
    reject(schedule, broken, "Incorrect again Top activity mask", "a Gate slot in the again mask");

    broken = shape;
    const auto clkInput = graph.opOperands(f.clk).front();
    const auto input = std::ranges::find(broken.input, clkInput, &emit::Statement::servedValue);
    require(input != broken.input.end(), "The fixture lacks a direct Event input statement");
    constexpr std::string_view trigger = "need_event_ = true;";
    const auto triggerAt = input->code.find(trigger);
    require(triggerAt != std::string::npos, "The direct Event input must set need_event");
    input->code.erase(triggerAt, trigger.size());
    reject(schedule, broken, "Incorrect need_event publication in p_input", "an omitted direct Event input trigger");
    std::cout << "R15 event Shape: 2 continuation verifier mutations rejected\n";
}

void testSemanticPartition()
{
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto a = fixture.input("a");
    const auto b = fixture.input("b");
    const auto private1 = fixture.add(grh::op::bitXor, "private1", {a, b});
    const auto private2 = fixture.add(grh::op::bitNot, "private2", {fixture.value(private1)});
    const auto shared = fixture.add(grh::op::bitAnd, "shared", {fixture.value(private2), a});
    const auto visible = fixture.add(grh::op::bitNot, "visible", {fixture.value(shared)});
    const auto right = fixture.add(grh::op::bitXor, "right", {fixture.value(shared), b});
    const auto last = fixture.add(grh::op::bitOr, "last", {fixture.value(visible), fixture.value(right)});
    graph.bindOutputPort("tap", fixture.value(visible));
    graph.bindOutputPort("out", fixture.value(last));

    const auto one = runSemanticPartition(fixture, "-capacity=1");
    require(ownerOf(one, private1) == ownerOf(one, shared) &&
            ownerOf(one, private2) == ownerOf(one, shared),
            "A private expression must remain intact even at capacity one");
    require(ownerOf(one, shared) != ownerOf(one, visible) && ownerOf(one, shared) != ownerOf(one, right),
            "A shared result must remain available to both readers");
    require(ownerOf(one, visible) != ownerOf(one, last),
            "An output port must preserve its intermediate semantic result");
    require(ownerOf(one, right) == ownerOf(one, last),
            "A private branch feeding an observable expression must stay inside that expression");
    const auto two = runSemanticPartition(fixture, "-capacity=2");
    require(one.partitionMode == partition::PartitionMode::Semantic &&
            two.partitionMode == partition::PartitionMode::Semantic &&
            one.units == two.units && one.semanticOwners.size() == one.units.size() &&
            one.semanticOwners == two.semanticOwners,
            "Changing supernode capacity changed the checkpointed semantic ownership");
    require(two.nodes.size() < one.nodes.size(),
            "Packing two connected semantic nodes must exercise the second layer");
    for (const auto& group : one.nodes) {
        const auto packed = ownerOf(two, group.members.front());
        for (const auto op : group.members)
            require(ownerOf(two, op) == packed, "Packing must keep every semantic node whole");
    }
    for (const auto& packed : two.nodes) {
        std::vector<partition::NodeId> roots;
        for (const auto op : packed.members) {
            const auto root = ownerOf(one, op);
            if (std::ranges::find(roots, root) == roots.end())
                roots.push_back(root);
        }
        require(roots.size() <= 2, "Final supernode exceeds its semantic-node capacity");
    }
    for (std::size_t unit = 0; unit < one.units.size(); ++unit) {
        const auto root = one.semanticOwners.at(unit);
        require(root < one.units.size() && one.semanticOwners[root] == root &&
                ownerOf(one, one.units[unit]) == ownerOf(one, one.units[root]),
                "Serialized semantic root does not own this operation at capacity one");
    }
}

void testSemanticReconvergence()
{
    for (const bool exportLeft : {false, true}) {
        Fixture f;
        const auto a = f.input("a");
        const auto b = f.input("b");
        const auto fork = f.add(grh::op::bitXor, "fork", {a, b});
        const auto left = f.add(grh::op::bitAnd, "left", {f.value(fork), f.value(fork)});
        const auto right = f.add(grh::op::bitNot, "right", {f.value(fork)});
        const auto join = f.add(grh::op::bitOr, "join", {f.value(left), f.value(right)});
        f.graph.bindOutputPort("out", f.value(join));
        if (exportLeft)
            f.graph.bindOutputPort("tap", f.value(left));

        const auto one = runSemanticPartition(f, "-capacity=1");
        const auto sink = ownerOf(one, join);
        require(ownerOf(one, right) == sink, "The private right branch belongs to the join");
        if (exportLeft) {
            require(ownerOf(one, left) != sink && ownerOf(one, fork) != sink &&
                    ownerOf(one, fork) != ownerOf(one, left),
                    "The tapped branch and producer serving both roots need distinct semantic nodes");
        } else {
            require(ownerOf(one, fork) == sink && ownerOf(one, left) == sink,
                    "All uses reconverge at one observable result, including repeated operands");
        }
        const auto fifteen = runSemanticPartition(f, "-capacity=15");
        require(one.units == fifteen.units && one.semanticOwners == fifteen.semanticOwners,
                "Supernode capacity changed ownership in a reconvergent expression");
    }
}

void testSemanticEffectBoundaries()
{
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto a = fixture.input("a");
    const auto b = fixture.input("b");
    const auto sharedPhase = fixture.add(grh::op::bitAnd, "shared_phase", {a, b});
    const auto edge = fixture.add(sim::op::edgeDetect, "event", {fixture.value(sharedPhase)});
    graph.setAttr(edge, "edge", std::string("posedge"));
    graph.setAttr(edge, "prevInit", std::string("1'h0"));
    graph.setAttr(edge, "sampleScope", std::string("event-round"));
    graph.setAttr(edge, "historyUpdate", std::string("unconditional"));
    const auto reader = fixture.add(grh::op::bitNot, "compute_reader", {fixture.value(sharedPhase)});
    graph.bindOutputPort("out", fixture.value(reader));
    std::vector<OperationId> writes;
    for (int i = 0; i < 3; ++i) {
        const auto name = "q" + std::to_string(i);
        const auto state = fixture.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(graph, state, fixture.bit);
        const auto write = fixture.add(sim::op::registerWritePort, "write_" + name,
                                       {fixture.value(edge), a, b}, false);
        graph.setAttr(write, "regSymbol", name);
        graph.setAttr(write, "writerOrder", int64_t{0});
        graph.setAttr(write, simplify::writeGroupAttr, int64_t{1});
        writes.push_back(write);
    }
    const auto call = fixture.add(sim::op::systemTask, "display", {fixture.value(edge), a, b}, false);
    graph.setAttr(call, "name", std::string("$display"));
    graph.setAttr(call, "procKind", std::string("always"));
    graph.setAttr(call, "hasTiming", true);
    graph.setAttr(call, "eventDriven", true);
    const auto one = runSemanticPartition(fixture, "-capacity=1");
    require(std::ranges::find(one.cones.visible, fixture.value(sharedPhase)) != one.cones.visible.end() &&
            ownerOf(one, sharedPhase) != ownerOf(one, reader),
            "Compute must publish a result also observed by Event");
    require(one.nodes[ownerOf(one, call)].kind == partition::NodeKind::Call,
            "An event-driven call must preserve its scheduling effect");
    for (const auto write : writes)
        require(one.nodes[ownerOf(one, write)].members == std::vector{write},
                "Grouping annotated writes after ordering must respect semantic capacity one");
}

void testSemanticStateRead()
{
    Fixture f;
    const auto data = f.input("data");
    const auto edge = f.add(sim::op::edgeDetect, "edge", {f.input("clk")});
    f.graph.setAttr(edge, "edge", std::string("posedge"));
    f.graph.setAttr(edge, "prevInit", std::string("1'h0"));
    f.graph.setAttr(edge, "sampleScope", std::string("event-round"));
    f.graph.setAttr(edge, "historyUpdate", std::string("unconditional"));
    const auto state = f.add(grh::op::registerDecl, "q", {}, false);
    grh::setStateLogicalType(f.graph, state, f.bit);
    const auto read = [&](std::string_view name) {
        const auto op = f.add(grh::op::registerReadPort, name, {});
        f.graph.setAttr(op, "regSymbol", std::string("q"));
        return op;
    };
    const auto observe = [&](std::string_view name, OperationId op) {
        const auto consumer = f.add(grh::op::bitXor, name, {f.value(op), data});
        f.graph.bindOutputPort(name, f.value(consumer));
        return consumer;
    };

    const auto privateRead = read("private_read");
    const auto privateUse = observe("private_use", privateRead);
    const auto tappedRead = read("tapped_read");
    f.graph.bindOutputPort("tap", f.value(tappedRead));
    const auto tappedUse = observe("tapped_use", tappedRead);
    const auto sharedRead = read("shared_read");
    const auto firstUse = observe("first_use", sharedRead);
    const auto secondUse = observe("second_use", sharedRead);
    const auto acrossWrite = read("before_write");
    const auto write = f.add(sim::op::registerWritePort, "write_q", {f.value(edge), data, data}, false);
    f.graph.setAttr(write, "regSymbol", std::string("q"));
    f.graph.setAttr(write, "writerOrder", int64_t{0});
    const auto laterUse = observe("after_write", acrossWrite);

    const auto one = runSemanticPartition(f, "-capacity=1");
    require(ownerOf(one, privateRead) == ownerOf(one, privateUse),
            "An expression must own its private round-entry state read");
    require(ownerOf(one, tappedRead) != ownerOf(one, tappedUse) &&
            ownerOf(one, sharedRead) != ownerOf(one, firstUse) && ownerOf(one, sharedRead) != ownerOf(one, secondUse),
            "A tapped or independently shared state read must retain its semantic boundary");
    require(ownerOf(one, acrossWrite) != ownerOf(one, laterUse),
            "A state read must keep its boundary across a write to its declaration");
    require(one.states.size() == 1 && one.states.front().declaration == state &&
            std::ranges::find(one.states.front().readers, ownerOf(one, privateUse)) != one.states.front().readers.end(),
            "The expression containing the private state read must receive state changes");
    const auto fifteen = runSemanticPartition(f, "-capacity=15");
    require(one.units == fifteen.units && one.semanticOwners == fifteen.semanticOwners,
            "Supernode capacity changed the semantic ownership of a state read");
}

void testSemanticReadyOrder()
{
    Fixture f;
    const auto data = f.input("data");
    const auto latch = f.add(grh::op::latch, "q", {}, false);
    grh::setStateLogicalType(f.graph, latch, f.bit);
    const auto first = f.add(grh::op::bitNot, "first", {data});
    f.graph.bindOutputPort("out_first", f.value(first));
    const auto write = f.add(sim::op::latchWritePort, "write_q", {data, f.value(first)}, false);
    f.graph.setAttr(write, "latchSymbol", std::string("q"));
    f.graph.setAttr(write, "writerOrder", int64_t{0});
    const auto second = f.add(grh::op::bitXor, "second", {data, f.value(first)});
    f.graph.bindOutputPort("out_second", f.value(second));

    const auto one = runSemanticPartition(f, "-capacity=1");
    require(ownerOf(one, first) < ownerOf(one, second) && ownerOf(one, second) < ownerOf(one, write),
            "Two ready readers of first should schedule its dependent expression before the write");
    const auto two = runSemanticPartition(f, "-capacity=2");
    require(one.semanticOwners == two.semanticOwners && ownerOf(two, first) == ownerOf(two, second) &&
            ownerOf(two, first) < ownerOf(two, write),
            "The two visible expression roots should share a box before their dependent write");
}

void testSemanticDegreeOne()
{
    Fixture fixture;
    const auto a = fixture.input("a");
    const auto b = fixture.input("b");
    const auto producer = fixture.add(grh::op::bitNot, "producer", {a});
    const auto left = fixture.add(grh::op::bitNot, "left", {fixture.value(producer)});
    const auto right = fixture.add(grh::op::bitNot, "right", {fixture.value(producer)});
    const auto extra = fixture.add(grh::op::bitXor, "extra_input", {fixture.value(producer), b});
    const auto observe = [&](std::string name, OperationId op) {
        const auto first = fixture.add(grh::op::bitAnd, name + "_and", {fixture.value(op), a});
        const auto second = fixture.add(grh::op::bitOr, name + "_or", {fixture.value(op), b});
        fixture.graph.bindOutputPort(name + "_one", fixture.value(first));
        fixture.graph.bindOutputPort(name + "_two", fixture.value(second));
    };
    observe("left", left);
    observe("right", right);
    observe("extra", extra);
    for (unsigned index = 0; index < 14; ++index) {
        const auto name = "child" + std::to_string(index);
        observe(name, fixture.add(grh::op::bitNot, name, {fixture.value(producer)}));
    }

    const auto run = [&](const char* mode, const char* capacity) {
        const TestGeneration selected{"-gen-semantic-degree-one=" + std::string(mode)};
        return runSemanticPartition(fixture, capacity);
    };
    const auto off = run("off", "-capacity=1");
    const auto strict = run("strict", "-capacity=2");
    const auto coarse = run("coarse", "-capacity=2");
    const auto strict15 = run("strict", "-capacity=15");
    const auto coarse15 = run("coarse", "-capacity=15");
    const auto strictBox = ownerOf(strict, producer);
    const auto coarseBox = ownerOf(coarse, producer);
    require(off.semanticOwners == strict.semanticOwners && off.semanticOwners == coarse.semanticOwners &&
            off.semanticOwners == strict15.semanticOwners && off.semanticOwners == coarse15.semanticOwners,
            "Coarsening changed first-layer ownership");
    require((ownerOf(strict, left) == strictBox) != (ownerOf(strict, right) == strictBox) &&
            strict.nodes[strictBox].oversizedSemanticRoots == 0, "Strict capacity accepted three roots");
    require(ownerOf(coarse, left) == coarseBox && ownerOf(coarse, right) == coarseBox &&
            ownerOf(coarse, extra) != coarseBox && coarse.nodes[coarseBox].members.size() == 17 &&
            coarse.nodes[coarseBox].oversizedSemanticRoots == 17,
            "The one-input fanout should form one oversized box, excluding a branch with another input");
    const auto& capped = strict15.nodes[ownerOf(strict15, producer)];
    const auto& oversized = coarse15.nodes[ownerOf(coarse15, producer)];
    require(capped.members.size() == 15 && capped.oversizedSemanticRoots == 0 &&
            oversized.members.size() == 17 && oversized.oversizedSemanticRoots == 17,
            "The K=15 policies counted a cluster differently from its original semantic roots");
}

void testSemanticTerminalCommits()
{
    Fixture f;
    auto& graph = f.graph;
    const auto edge = f.add(sim::op::edgeDetect, "edge", {f.input("clk")});
    const auto enable = f.input("enable");
    const auto data = f.input("data");
    graph.setAttr(edge, "edge", std::string("posedge"));
    graph.setAttr(edge, "prevInit", std::string("1'h0"));
    graph.setAttr(edge, "sampleScope", std::string("event-round"));
    graph.setAttr(edge, "historyUpdate", std::string("unconditional"));

    const auto terminal = f.add(sim::op::systemTask, "stop", {f.value(edge), enable}, false);
    graph.setAttr(terminal, "name", std::string("$stop"));
    graph.setAttr(terminal, "procKind", std::string("always"));
    graph.setAttr(terminal, "hasTiming", true);
    graph.setAttr(terminal, "eventDriven", true);
    const auto import = f.add(grh::op::dpicImport, "foreign", {}, false);
    graph.setAttr(import, "argsName", std::vector<std::string>{"d"});
    graph.setAttr(import, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(import, "argsWidth", std::vector<int64_t>{1});
    graph.setAttr(import, "argsSigned", std::vector<bool>{false});
    graph.setAttr(import, "hasReturn", true);
    graph.setAttr(import, "returnWidth", int64_t{1});
    graph.setAttr(import, "returnSigned", false);
    const auto call = f.add(sim::op::dpicCall, "later_call", {f.value(edge), enable, data});
    graph.setAttr(call, "targetImportSymbol", std::string("foreign"));
    graph.setAttr(call, "procKind", std::string("always"));
    graph.setAttr(call, "hasTiming", true);
    graph.setAttr(call, "eventDriven", true);

    const auto writer = [&](std::string_view name, ValueId value) {
        const auto declaration = f.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(graph, declaration, f.bit);
        const auto write = f.add(sim::op::registerWritePort, std::string(name) + "_write",
                                 {f.value(edge), enable, value}, false);
        graph.setAttr(write, "regSymbol", std::string(name));
        graph.setAttr(write, "writerOrder", int64_t{0});
        return write;
    };
    const auto prerequisite = f.add(grh::op::bitNot, "write_data", {data});
    const auto before = writer("before", f.value(prerequisite));
    const auto after = writer("after", f.value(call));
    const auto publicValue = f.add(grh::op::bitNot, "public_write_data", {data});
    graph.bindOutputPort("public_data", f.value(publicValue));
    const auto visibleWrite = writer("visible", f.value(publicValue));

    const auto schedule = runSemanticPartition(f, "-capacity=15");
    require(ownerOf(schedule, before) < ownerOf(schedule, terminal) &&
            ownerOf(schedule, terminal) < ownerOf(schedule, call) &&
            ownerOf(schedule, call) < ownerOf(schedule, after),
            "Commit writes with ready inputs before stop, and preserve a later call's write dependency");
    for (const auto* mode : {"strict", "coarse"}) {
        const TestGeneration selected{"-gen-semantic-degree-one=" + std::string(mode)};
        const auto candidate = runSemanticPartition(f, "-capacity=15");
        require(ownerOf(candidate, prerequisite) == ownerOf(candidate, before) &&
                ownerOf(candidate, publicValue) != ownerOf(candidate, visibleWrite) &&
                ownerOf(candidate, before) < ownerOf(candidate, terminal) &&
                ownerOf(candidate, terminal) < ownerOf(candidate, call) &&
                ownerOf(candidate, call) < ownerOf(candidate, after),
                "Degree-one contraction disturbed terminal or held-result dependencies");
    }
}

void testCostAbsorbsSmallNode()
{
    Fixture fixture;
    const auto a = fixture.input("a");
    const auto b = fixture.input("b");
    const auto left = fixture.add(grh::op::bitNot, "left", {a});
    const auto right = fixture.add(grh::op::bitOr, "right", {a, b});
    fixture.graph.bindOutputPort("out_left", fixture.value(left));
    fixture.graph.bindOutputPort("out_right", fixture.value(right));
    const auto equal = buildPartition(fixture, partition::PartitionMode::Equal, 1);
    const auto adjacent = buildPartition(fixture, partition::PartitionMode::Adjacent, 4);
    require(ownerOf(equal, left) != ownerOf(equal, right), "different-source groups started merged");
    require(ownerOf(adjacent, left) == ownerOf(adjacent, right),
            "entering separately should cost more than running a small node on an extra wake");
}

void testGraphContraction()
{
    Fixture fixture;
    std::vector<ValueId> inputs;
    for (int i = 0; i < 8; ++i)
        inputs.push_back(fixture.input("in_" + std::to_string(i)));
    const auto sortedInput = [](ValueId value) {
        partition::WakeSources sources{};
        partition::addSource(sources, value.index, false);
        return sources;
    };
    std::ranges::sort(inputs, {}, sortedInput);
    const auto first = fixture.add(grh::op::bitNot, "first", {inputs[0]});
    const auto unrelated = fixture.add(grh::op::bitNot, "unrelated", {inputs[1]});
    const auto next = fixture.add(grh::op::bitOr, "next", {fixture.value(first), inputs.back()});
    fixture.graph.bindOutputPort("first_out", fixture.value(first));
    fixture.graph.bindOutputPort("unrelated_out", fixture.value(unrelated));
    fixture.graph.bindOutputPort("next_out", fixture.value(next));
    const auto adjacent = buildPartition(fixture, partition::PartitionMode::Adjacent, 1);
    const auto serial = buildPartition(fixture, partition::PartitionMode::Graph, 1);
    const auto parallel = buildPartition(fixture, partition::PartitionMode::Graph, 4);
    require(ownerOf(adjacent, first) != ownerOf(adjacent, next), "adjacent mode crossed an independent node");
    require(ownerOf(serial, first) == ownerOf(serial, next) &&
            ownerOf(serial, first) != ownerOf(serial, unrelated), "graph mode missed a nonconsecutive dependency");
    require(serial.compute == parallel.compute && serial.nodes.size() == parallel.nodes.size(),
            "graph contraction order changed with thread count");
    for (partition::NodeId i = 0; i < serial.nodes.size(); ++i)
        require(serial.nodes[i].members == parallel.nodes[i].members,
                "graph contraction membership changed with thread count");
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
        graph.setAttr(op, simplify::writeGroupAttr, group);
    };
    // Contracting both clock groups would require each to execute first.
    write("x_first", "x", fire0, 0, 1);
    write("y_first", "y", fire1, 0, 2);
    write("x_last", "x", fire1, 1, 2);
    write("y_last", "y", fire0, 1, 1);
    for (const auto name : {"grhsim-partition-cones", "grhsim-partition-coarsen", "grhsim-partition-merge",
                            "grhsim-partition-duplicate", "grhsim-partition-order", "grhsim-partition-verify"})
        f.pass(name, "-threads=4", "-capacity=8");
    const auto schedule = partition::readSchedule(graph);
    const auto stats = partition::collectStats(graph, schedule);
    require(stats.writes == 3 && stats.writeGroups == 1 && stats.groupedWrites == 2 &&
            stats.singletonGroupWrites == 2 && stats.nbaStates == 0,
            "Grouping did not preserve opposite writer orders without deferring state");
}
} // namespace

int main(int argc, char** argv)
{
    try {
        const TestGeneration generation{argc == 2 ? argv[1] : "-gen-track-provenance=0"};
        testNativeInsertion();
        testZeroInitializerElision();
        testCones();
        testEventAnnotationGates();
        testCanonicalEventAnnotation();
        testEventAnnotationOutsideCompute();
        testEventAnnotationEffects();
        testEventCensusStatsOutput();
        testEffectCensusCanonicalGuard();
        testEffectCensusConstantGuardAcrossStates();
        testEffectCensusConstantGuardWithinState();
        testEffectCensusOppositeWriteOrders();
        testEffectGuardTuples();
        testEffectCensusExternalStateCone();
        testEffectCensusMutualStateReads();
        testPartitionStatsAndRegistration();
        testFixedPointCapacity();
        testWakeSources();
        testExactWakeSources();
        testFixedWakeCost();
        testTopoMinCut();
        testSplitSharedValues();
        testInlineCapacity();
        testExpressionCapacity();
        testUnlimitedSameSources();
        testIndependentWriteCapacity();
        testEventGuideWindows();
        testEventGuideNotifications();
        testEventContractionLargeFanout();
        testEventContractionPublication();
        testEventContractionSharedSources();
        testEventGuardedDataCost();
        testEventPackingWakeAndGuard();
        testFiniteSiblings();
        testParallelRegionPacking();
        testEventSiblings();
        testEventPackingStructuralOverlap();
        testCoEnabledRegisterWakes();
        testEventPackingCrossDomain();
        testEventPackingMask();
        testEventPackingPublication();
        testInheritedPartitionCosts();
        testEmitBudgets();
        testSchedulePlanRoundTrip();
        testScheduleCheckpointRefusals();
        testEventMixedPlanEmits();
        testEventMuxLowering();
        testWriteSegments();
        testBoundedWideLoadCaches();
        testBitIntWidths();
        testWideConcat();
        testRepeatedLeaves();
        testScalarExpressions();
        testEventArrayWriteAddress();
        testSingleCellGuards();
        testBytePulseDispatch();
        testReaderSignals();
        testForwardByteTableRanges();
        testActivityTableShards();
        testUnsignedWriteBounds();
        testEventMixedLocalPlanning();
        testEventWriteCones();
        testSharedWriteCones();
        testEventConstantWrites();
        testPublicationCosts();
        testEventSingleLeafCommit();
        testMergedEntryRead();
        testEventScalarCommit();
        testWriteRunEpilogue();
        testStickyEnablePlan();
        testStickySplit();
        testStickyImmediateTask();
        testLargePrivateTask();
        testFeedbackGuard();
        testTaskArgumentIsolation();
        testStickyDecoderCut();
        testStickyWriteRanges(false);
        testStickyWriteRanges(true);
        testStickyArrayReaders();
        testLeafTable();
        testShortRowPublications();
        testShortWriteRuns();
        testHandBuiltEventMixedPlanRoundTrip();
        testEventActivityPlanRoundTrip();
        testEventWriteDataCopies();
        testEventConeCopies();
        testEventTwoLayerWriteGroups();
        testGsimByteBudgetsAndDynamicCounts();
        testEventTwoLayerPrivateCones();
        testEventTwoLayerReconvergence();
        testEventTwoLayerCalls();
        testEventTwoLayerDecodeFamily();
        testEventTwoLayerNbaSuffix();
        testEventTwoLayerIndependentCycles();
        testEventConstantBoundary();
        testEventTwoLayerInheritedDetectorShape();
        testSemanticPartition();
        testSemanticReconvergence();
        testSemanticEffectBoundaries();
        testSemanticStateRead();
        testSemanticReadyOrder();
        testSemanticDegreeOne();
        testSemanticTerminalCommits();
        testCostAbsorbsSmallNode();
        testGraphContraction();
        testWriteGroupDependency();
        testGrhsimEventCompute();
        testGrhsimEventContinuation();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
