#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "core/store.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/pass_factory.hpp"

#include "grhsim_partition_interpreter.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace transform = wolvrix::lib::transform;
namespace simplify = transform::simplify;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

OperationId constant(Graph& graph, std::string_view name, ValueId result)
{
    const auto operation = graph.createOperation(grh::op::constant, graph.internSymbol(name));
    graph.addResult(operation, result);
    graph.setAttr(operation, "constValue", std::string("1'h0"));
    return operation;
}

ValueId value(Graph& graph, std::string_view name)
{
    return graph.createValue(graph.internSymbol(name), 1, false);
}

bool run(Design& design, std::string_view name, std::initializer_list<std::string_view> options = {},
         std::size_t threads = 4)
{
    const auto threadOption = "-threads=" + std::to_string(threads);
    std::vector<std::string_view> arguments{threadOption};
    arguments.insert(arguments.end(), options.begin(), options.end());
    std::string error;
    auto pass = transform::makePass(name, arguments, error);
    require(static_cast<bool>(pass), error);
    PassManager manager;
    manager.addPass(std::move(pass));
    PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (!result.success) {
        for (const auto& diagnostic : diagnostics.messages())
            std::cerr << diagnostic.context << ' ' << diagnostic.message << '\n';
        throw std::runtime_error("Stage-one pass failed: " + std::string(name));
    }
    return result.changed;
}

void checkModelAndElimination()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    graph.bindInputPort("in", value(graph, "in"));
    const auto output = value(graph, "out");
    const auto outputOp = constant(graph, "drive_out", output);
    graph.bindOutputPort("out", output);
    const auto visible = value(graph, "visible");
    constant(graph, "drive_visible", visible);
    graph.addDeclaredSymbol(graph.valueSymbol(visible));
    const auto dead = value(graph, "unused");
    constant(graph, "drive_unused", dead);
    const auto task = graph.createOperation(grh::op::systemTask, graph.internSymbol("print"));
    graph.addOperand(task, dead);
    graph.setAttr(task, "name", std::string("display"));
    graph.setAttr(task, "procKind", std::string("always_comb"));
    graph.setAttr(task, "hasTiming", false);
    const auto unrelated = value(graph, "orphan");
    constant(graph, "drive_orphan", unrelated);
    const auto external = value(graph, "external_port");
    constant(graph, "drive_external", external);
    graph.setMetadata("firrtl.externalInstanceInputPorts", std::vector<std::string>{"external_port"});
    const auto declaration = graph.createOperation(grh::op::dpicImport, graph.internSymbol("dpi_decl"));

    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    run(design, "grhsim-simplify-activity");
    require(simplify::activity(graph, output) == simplify::defaultActivity, "Value default rate is missing");
    require(simplify::activity(graph, outputOp) == simplify::defaultActivity, "Operation default rate is missing");
    simplify::setActivity(graph, output, 0.25);
    simplify::setActivity(graph, outputOp, 0.5);
    simplify::setActivity(graph, unrelated, 0.75);
    require(simplify::activity(graph, output) == 0.25, "Value override is missing");
    const double baseCost = graph.operations().size() - 0.5;
    require(simplify::evaluateModel(graph, 1) == baseCost && simplify::evaluateModel(graph, 4) == baseCost,
            "Model did not use operation activities");
    run(design, "grhsim-simplify-eliminate");
    require(!graph.findValue("orphan") && !graph.findOperation("drive_orphan"), "Dead code remains");
    require(graph.findOperation("dpi_decl") == declaration && graph.findOperation("print") == task &&
            graph.findValue("unused") == dead && graph.findValue("visible") == visible &&
            graph.findValue("external_port") == external &&
            graph.inputPortValue("in") && graph.outputPortValue("out"), "A liveness root was removed");
    require(simplify::evaluateModel(graph, 4) == baseCost - 1.0, "Wrong model after elimination");
    for (const auto name : {"grhsim-simplify-share", "grhsim-simplify-cheapen", "grhsim-simplify-state",
                            "grhsim-simplify-verify", "grhsim-simplify-model"})
        run(design, name);
    require(graph.metadata("f54.m1.version") == AttributeValue(std::string(simplify::modelVersion)),
            "Model version was not published");
    require(graph.metadata("f54.m1.c-op") == AttributeValue(simplify::evaluateModel(graph, 4)), "Model score was not published");
}

void checkBadGraph()
{
    Design design;
    auto& graph = design.createGraph("broken");
    design.markAsTop("broken");
    const auto wire = value(graph, "feedback");
    const auto operation = graph.createOperation(grh::op::bitNot, graph.internSymbol("feedback_op"));
    graph.addOperand(operation, wire);
    graph.addResult(operation, wire);
    graph.bindOutputPort("out", wire);
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-activity");
    const auto cycle = simplify::verifyGraph(graph, 4);
    require(std::ranges::any_of(cycle, [](const auto& message) {
        return message.find("feedback_op") != std::string::npos && message.find("cycle") != std::string::npos;
    }), "A cycle was accepted or its operation was not identified");
    graph.setAttr(operation, simplify::activityAttr, 2.0);
    const auto invalidRate = simplify::verifyGraph(graph, 4);
    require(std::ranges::any_of(invalidRate, [](const auto& message) {
        return message.find("feedback_op") != std::string::npos && message.find("activity") != std::string::npos;
    }), "Invalid operation rate was accepted");
}

void checkModelGate()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const auto output = value(graph, "out");
    constant(graph, "drive_out", output);
    graph.bindOutputPort("out", output);
    const auto orphan = value(graph, "orphan");
    const auto driver = constant(graph, "drive_orphan", orphan);
    const auto unwritten = value(graph, "unwritten");

    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-activity");
    simplify::setActivity(graph, driver, 0.0);
    const auto revision = design.revision();
    require(!run(design, "grhsim-simplify-eliminate", {"-require-model-decrease"}) &&
            revision == design.revision(), "Equal-cost elimination changed the graph");
    require(graph.findOperation("drive_orphan") == driver && graph.findValue("unwritten") == unwritten,
            "A rejected elimination removed an entity");

    simplify::setActivity(graph, driver, 0.25);
    const auto cost = simplify::evaluateModel(graph, 1);
    require(run(design, "grhsim-simplify-eliminate", {"-require-model-decrease"}),
            "Lower-cost elimination was rejected");
    require(!graph.findOperation("drive_orphan") && !graph.findValue("orphan") &&
            !graph.findValue("unwritten") && simplify::evaluateModel(graph, 4) == cost - 0.25,
            "Accepted elimination differs from its modeled change");
    require(!run(design, "grhsim-simplify-eliminate", {"-require-model-decrease"}),
            "Elimination did not reach a fixed point");
}

void checkProjection()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const auto signal = graph.createValue(graph.internSymbol("signal"), 7, true, ValueType::Logic, {},
                                          LogicDomain::FourState);
    graph.bindInputPort("signal", signal);
    require(run(design, "grhsim-simplify-project-two-state"), "Stage-one projection skipped four-state logic");
    const auto type = graph.valueLogicalType(signal);
    require(type.domain == LogicDomain::TwoState && type.width == 7 && type.isSigned,
            "Two-state projection altered the value geometry");
    require(!run(design, "grhsim-simplify-project-two-state"), "Two-state projection was not idempotent");
}

void makeOptimizationGraph(Design& design)
{
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    const auto makeValue = [&](std::string_view name,
                               const LogicalType& type = {ValueType::Logic, 8, false, LogicDomain::TwoState, {}}) {
        return graph.createValue(graph.internSymbol(name), type);
    };
    const auto makeOp = [&](OperationKind kind, std::string_view name, ValueId result,
                            std::initializer_list<ValueId> operands) {
        const auto id = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto operand : operands) graph.addOperand(id, operand);
        if (result) graph.addResult(id, result);
        return id;
    };
    const auto literal = [&](std::string_view name, std::string bits,
                             const LogicalType& type = {ValueType::Logic, 8, false, LogicDomain::TwoState, {}}) {
        const auto result = makeValue(name, type);
        const auto id = makeOp(grh::op::constant, std::string(name) + "_op", result, {});
        graph.setAttr(id, "constValue", std::move(bits));
        return result;
    };
    const auto data = makeValue("data");
    const auto select = makeValue("select", bit);
    const auto clock = makeValue("clock", bit);
    graph.bindInputPort("data", data);
    graph.bindInputPort("select", select);
    graph.bindInputPort("clock", clock);

    const auto two = literal("two", "8'h2");
    const auto three = literal("three", "8'h3");
    const auto five = makeValue("five");
    makeOp(grh::op::add, "fold_sum", five, {two, three});
    const auto mask = literal("mask", "8'ha5");
    const auto duplicateMask = literal("duplicate_mask", "8'ha5");
    const auto left = makeValue("left");
    const auto right = makeValue("right");
    makeOp(grh::op::bitXor, "left_xor", left, {data, mask});
    makeOp(grh::op::bitXor, "right_xor", right, {data, duplicateMask});
    const auto selected = makeValue("selected");
    makeOp(grh::op::mux, "select_data", selected, {select, left, right});
    const auto copied = makeValue("copied");
    makeOp(grh::op::assign, "copy_selected", copied, {selected});
    const auto zero = literal("zero", "8'h0");
    const auto extended = makeValue("extended", {ValueType::Logic, 16, false, LogicDomain::TwoState, {}});
    makeOp(grh::op::concat, "extend", extended, {zero, copied});
    const auto sliced = makeValue("sliced");
    const auto slice = makeOp(grh::op::sliceStatic, "slice", sliced, {extended});
    graph.setAttr(slice, "sliceStart", int64_t{0});
    graph.setAttr(slice, "sliceEnd", int64_t{7});
    const auto zeroView = makeValue("zero_view");
    makeOp(grh::op::mux, "zero_mux", zeroView, {select, zero, zero});
    const auto masked = makeValue("masked");
    makeOp(grh::op::bitOr, "or_zero", masked, {sliced, zeroView});
    const auto outputData = makeValue("output_data");
    const auto output = makeValue("out");
    makeOp(grh::op::add, "drive_out", outputData, {masked, five});
    makeOp(grh::op::assign, "named_output_copy", output, {outputData});
    graph.bindOutputPort("out", output);
    graph.addDeclaredSymbol(graph.valueSymbol(output));

    const auto declaration = makeOp(grh::op::registerDecl, "q", {}, {});
    grh::setStateLogicalType(graph, declaration, byte);
    grh::setStateInitSpec(graph, declaration, {{grh::InitKind::Constant, "8'h0"}});
    const auto enable = literal("enable", "1'h1", bit);
    const auto clockAlias = makeValue("clock_alias", bit);
    makeOp(grh::op::assign, "clock_copy", clockAlias, {clock});
    const auto q = makeValue("read_q");
    graph.setAttr(makeOp(grh::op::registerReadPort, "read_q_op", q, {}), "regSymbol", std::string("q"));
    graph.bindOutputPort("read_q", q);
    const auto hold = makeValue("write_data");
    makeOp(grh::op::mux, "write_hold_mux", hold, {select, outputData, q});
    const auto writer = makeOp(grh::op::registerWritePort, "write_q", {}, {enable, hold, clockAlias});
    graph.setAttr(writer, "regSymbol", std::string("q"));
    graph.setAttr(writer, "writerOrder", int64_t{0});
    graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});

    const auto r = makeOp(grh::op::registerDecl, "r", {}, {});
    grh::setStateLogicalType(graph, r, byte);
    grh::setStateInitSpec(graph, r, {{grh::InitKind::Constant, "8'h0"}});
    graph.addDeclaredSymbol(graph.operationSymbol(r));
    const auto enabledData = makeValue("enabled_write_data");
    makeOp(grh::op::mux, "guarded_write_mux", enabledData, {select, outputData, mask});
    const auto writeR = makeOp(grh::op::registerWritePort, "write_r", {}, {select, enabledData, clockAlias});
    graph.setAttr(writeR, "regSymbol", std::string("r"));
    graph.setAttr(writeR, "writerOrder", int64_t{0});
    graph.setAttr(writeR, "eventEdge", std::vector<std::string>{"posedge"});
}

transform::partition::Schedule makeSchedule(Graph& graph)
{
    namespace partition = transform::partition;
    partition::Schedule schedule;
    schedule.cones = partition::classifyCones(graph, 4);
    partition::coarsenGraph(graph, schedule, 4);
    partition::partitionGraph(graph, schedule, 4);
    partition::duplicateGraph(graph, schedule, {}, 4);
    partition::orderGraph(graph, schedule, 4);
    partition::buildBoundaries(graph, schedule, 4);
    const auto diagnostics = partition::verifySchedule(graph, schedule, 4);
    require(diagnostics.empty(), diagnostics.empty() ? "" : diagnostics.front());
    return schedule;
}

void checkOptimizations()
{
    Design baseline;
    Design candidate;
    for (auto* design : {&baseline, &candidate}) {
        makeOptimizationGraph(*design);
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-activity"})
            run(*design, pass);
    }
    auto& before = *baseline.findGraph("dut");
    auto& after = *candidate.findGraph("dut");
    const double initialCost = simplify::evaluateModel(after, 4);
    require(run(candidate, "grhsim-simplify-eliminate"), "Constant folding did not remove its producers");
    require(after.opKind(after.findOperation("fold_sum")) == grh::op::constant && !after.findOperation("two_op") &&
            !after.findOperation("three_op"), "Constant folding retained the original expression");
    require(run(candidate, "grhsim-simplify-share"), "CSE did not merge repeated expressions");
    require(!after.findOperation("right_xor") || !after.findOperation("left_xor"), "CSE retained both expressions");
    require(run(candidate, "grhsim-simplify-cheapen"), "Identity simplification made no progress");
    require(!after.findOperation("zero_mux") && !after.findOperation("or_zero"),
            "Identity simplification did not propagate through the alias chain in one pass");
    require(run(candidate, "grhsim-simplify-state"), "Writer normalization made no progress");
    while (run(candidate, "grhsim-simplify-eliminate") || run(candidate, "grhsim-simplify-share") ||
           run(candidate, "grhsim-simplify-cheapen") || run(candidate, "grhsim-simplify-state")) {}
    require(!after.findOperation("copy_selected") && !after.findOperation("select_data") &&
            !after.findOperation("slice") && !after.findOperation("or_zero"), "Redundant data operations remain");
    const auto out = after.findValue("out");
    require(!after.findOperation("named_output_copy") && !after.findValue("output_data") &&
            after.outputPortValue("out") == out && after.isDeclaredSymbol(after.valueSymbol(out)) &&
            after.valueDef(out) == after.findOperation("drive_out"), "Named copy forwarding lost the output identity");
    require(static_cast<bool>(after.findOperation("clock_copy")), "Clock source identity was erased");
    require(!after.findOperation("write_hold_mux") && !after.findOperation("guarded_write_mux") &&
            after.opOperands(after.findOperation("write_q"))[1] == after.inputPortValue("select"),
            "Writer normalization retained the hold or guarded mux");
    require(simplify::evaluateModel(after, 4) < initialCost, "Stage-one optimizations failed to reduce C_op");
    run(candidate, "grhsim-simplify-verify");
    auto baselineSchedule = makeSchedule(before);
    auto candidateSchedule = makeSchedule(after);
    grhsim_test::ScheduleInterpreter ref(baseline, before, baselineSchedule, {"q", "r"});
    grhsim_test::ScheduleInterpreter opt(candidate, after, candidateSchedule, {"q", "r"});
    for (uint64_t i = 0; i < 128; ++i) {
        const std::map<std::string, uint64_t> inputs{{"data", (i * 13) % 256}, {"select", (i / 3) % 2}, {"clock", i % 2}};
        const auto expected = ref.eval(inputs);
        const auto actual = opt.eval(inputs);
        require(expected.outputs == actual.outputs && expected.states == actual.states &&
                expected.rounds == actual.rounds && expected.effects == actual.effects,
                "Stage-one optimization changed the schedule interpreter's observation");
    }
}

struct StateFixture {
    static constexpr LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    static constexpr LogicalType byte{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};

    explicit StateFixture(Design& design) : graph(design.createGraph("dut"))
    {
        design.markAsTop("dut");
    }

    OperationId op(OperationKind kind, std::string_view name, std::initializer_list<ValueId> inputs,
                   ValueId result = {})
    {
        const auto id = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto input : inputs) graph.addOperand(id, input);
        if (result) graph.addResult(id, result);
        return id;
    }

    ValueId input(std::string_view name, const LogicalType& type = bit)
    {
        const auto id = graph.createValue(graph.internSymbol(name), type);
        graph.bindInputPort(name, id);
        return id;
    }

    ValueId literal(std::string_view name, const LogicalType& type, std::string bits)
    {
        const auto id = graph.createTemporaryValue(type);
        graph.setAttr(op(grh::op::constant, name, {}, id), "constValue", std::move(bits));
        return id;
    }

    OperationId reg(std::string_view name, std::string initial = "8'h00", const LogicalType& type = byte)
    {
        const auto id = op(grh::op::registerDecl, name, {});
        grh::setStateLogicalType(graph, id, type);
        grh::setStateInitSpec(graph, id, {{grh::InitKind::Constant, std::move(initial)}});
        return id;
    }

    ValueId read(std::string_view name, std::initializer_list<ValueId> indices = {}, bool output = true)
    {
        const auto id = graph.createTemporaryValue(byte);
        const auto kind = indices.size() ? grh::op::registerReadArrayPort : grh::op::registerReadPort;
        graph.setAttr(op(kind, std::string(name) + "_read", indices, id), "regSymbol", std::string(name));
        if (output) graph.bindOutputPort(name, id);
        return id;
    }

    void write(std::string_view name, std::string_view state, int64_t order,
               std::initializer_list<ValueId> operands, OperationKind kind = grh::op::registerWritePort)
    {
        const auto id = op(kind, name, operands);
        graph.setAttr(id, "regSymbol", std::string(state));
        graph.setAttr(id, "writerOrder", order);
        graph.setAttr(id, "eventEdge", std::vector<std::string>{"posedge"});
    }

    Graph& graph;
};

void makeStateGraph(Design& design)
{
    StateFixture fixture(design);
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock");
    const auto reset = fixture.input("reset");
    const auto select = fixture.input("select");
    const auto enable = fixture.input("enable");
    const auto a = fixture.input("a", fixture.byte);
    const auto b = fixture.input("b", fixture.byte);
    const auto index = fixture.input("index");
    const auto mask = fixture.input("mask", fixture.byte);
    const auto one = fixture.literal("true", fixture.bit, "1'b1");
    const auto resetValue = fixture.literal("reset_value", fixture.byte, "8'h35");
    const auto bank = LogicalType{ValueType::Logic, 16, false, LogicDomain::TwoState, {2}};
    const auto opposite = graph.createTemporaryValue(fixture.bit);
    fixture.op(grh::op::bitNot, "not_select", {select}, opposite);

    for (const auto name : {"priority", "exclusive", "interleaved", "same_mask", "restore", "hold", "identity"}) {
        fixture.reg(name);
        fixture.read(name);
    }
    // Create the last writer first, so operation ID cannot stand in for writerOrder.
    fixture.write("priority_last", "priority", 1, {enable, b, clock});
    fixture.write("priority_first", "priority", 0, {one, a, clock});
    fixture.write("exclusive_first", "exclusive", 0, {opposite, a, clock});
    fixture.write("exclusive_last", "exclusive", 1, {select, b, clock});
    fixture.write("interleaved_first", "interleaved", 0, {select, a, clock});
    fixture.write("interleaved_reset", "interleaved", 1, {one, resetValue, reset});
    fixture.write("interleaved_last", "interleaved", 2, {enable, b, clock});
    fixture.write("mask_first", "same_mask", 0, {one, a, mask, clock}, grh::op::registerWriteMaskPort);
    fixture.write("mask_last", "same_mask", 1, {enable, b, mask, clock}, grh::op::registerWriteMaskPort);

    fixture.write("restore_first", "restore", 0, {one, a, clock});
    fixture.write("restore_lanes", "restore", 1, {enable, graph.outputPortValue("restore"), mask, clock},
                  grh::op::registerWriteMaskPort);
    const auto holdData = graph.createTemporaryValue(fixture.byte);
    fixture.op(grh::op::mux, "hold_mux", {select, a, graph.outputPortValue("hold")}, holdData);
    fixture.write("hold_write", "hold", 0, {enable, holdData, clock});
    const auto identity = graph.outputPortValue("identity");
    fixture.write("identity_write", "identity", 0, {one, identity, mask, clock}, grh::op::registerWriteMaskPort);

    fixture.reg("never_written", "8'h35");
    fixture.reg("constant_after_reset", "8'h35");
    fixture.reg("different_init");
    fixture.read("never_written");
    fixture.read("constant_after_reset");
    fixture.read("different_init");
    fixture.write("constant_reset", "constant_after_reset", 0, {one, resetValue, reset});
    fixture.write("constant_normal", "constant_after_reset", 1, {select, resetValue, clock});
    fixture.write("different_reset", "different_init", 0, {one, resetValue, reset});

    for (const auto name : {"equal_a", "equal_b", "unequal_a"}) {
        fixture.reg(name, name == std::string_view("unequal_a") ? "8'h88" : "8'h00");
        fixture.read(name);
        fixture.write(std::string(name) + "_reset", name, 0, {one, resetValue, reset});
        fixture.write(std::string(name) + "_write", name, 1, {enable, a, clock});
    }

    fixture.reg("unused_register");
    fixture.reg("unused_memory", "16'h0", bank);
    fixture.reg("memory", "16'h1234", bank);
    fixture.write("unused_register_write", "unused_register", 0, {enable, a, clock});
    fixture.write("unused_memory_write", "unused_memory", 0, {select, index, b, clock},
                  grh::op::registerWriteArrayPort);
    fixture.write("memory_write", "memory", 0, {select, index, a, mask, clock}, grh::op::registerWriteArrayMaskPort);
    fixture.read("memory", {index});

    const auto probe = fixture.reg("named_probe");
    graph.addDeclaredSymbol(graph.operationSymbol(probe));
    fixture.write("probe_write", "named_probe", 0, {select, a, clock});
    fixture.reg("task_only");
    fixture.write("task_write", "task_only", 0, {one, b, clock});
    const auto task = fixture.op(grh::op::systemTask, "state_display", {enable, fixture.read("task_only", {}, false), clock});
    graph.setAttr(task, "name", std::string("display"));
    graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
    const auto foreign = fixture.op(grh::op::dpicImport, "observe_state", {});
    graph.setAttr(foreign, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(foreign, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(foreign, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(foreign, "argsSigned", std::vector<bool>{false});
    graph.setAttr(foreign, "hasReturn", false);
    fixture.reg("dpi_only");
    fixture.write("dpi_write", "dpi_only", 0, {one, a, clock});
    const auto dpi = fixture.op(grh::op::dpicCall, "state_dpi", {enable, fixture.read("dpi_only", {}, false), clock});
    graph.setAttr(dpi, "targetImportSymbol", std::string("observe_state"));
    graph.setAttr(dpi, "eventEdge", std::vector<std::string>{"posedge"});

    for (const auto name : {"group_a", "group_b", "group_other_gate", "group_other_enable"}) {
        fixture.reg(name);
        fixture.read(name);
    }
    fixture.write("group_write_a", "group_a", 0, {enable, a, clock});
    fixture.write("group_write_b", "group_b", 0, {enable, b, clock});
    fixture.write("group_write_other_gate", "group_other_gate", 0, {enable, b, reset});
    fixture.write("group_write_other_enable", "group_other_enable", 0, {select, b, clock});

    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-activity"})
        run(design, pass);
}

void compareStateSchedules(Design& baseline, Design& candidate)
{
    auto& before = *baseline.findGraph("dut");
    auto& after = *candidate.findGraph("dut");
    auto beforeSchedule = makeSchedule(before);
    auto afterSchedule = makeSchedule(after);
    grhsim_test::ScheduleInterpreter reference(baseline, before, beforeSchedule, {"memory", "named_probe", "restore"});
    grhsim_test::ScheduleInterpreter optimized(candidate, after, afterSchedule, {"memory", "named_probe", "restore"});
    const auto number = [](const auto& observation, std::string_view name) {
        const slang::SVInt value = slang::SVInt::fromString(observation.outputs.at(std::string(name)));
        return value.as<uint64_t>();
    };
    const auto changes = [](auto rounds) {
        rounds.erase(std::unique(rounds.begin(), rounds.end()), rounds.end());
        return rounds;
    };
    for (uint64_t step = 0; step < 128; ++step) {
        const auto cycle = step / 2;
        const auto clock = step % 2;
        const auto reset = uint64_t{clock && cycle % 7 == 1};
        const auto select = (cycle / 2) % 2;
        const auto enable = cycle % 2;
        const auto a = (0xa5 + 13 * cycle) % 256;
        const auto b = (0x3c + 19 * cycle) % 256;
        const auto mask = cycle % 5 ? uint64_t{0x0f} : uint64_t{0};
        const std::map<std::string, uint64_t> inputs{{"clock", clock}, {"reset", reset}, {"select", select},
                                                    {"enable", enable}, {"a", a}, {"b", b},
                                                    {"index", (cycle / 3) % 2}, {"mask", mask}};
        const auto expected = reference.eval(inputs);
        const auto actual = optimized.eval(inputs);
        for (const auto& [name, bits] : expected.outputs) {
            require(actual.outputs.contains(name) && actual.outputs.at(name) == bits,
                    "State optimization changed " + name + " at evaluation " + std::to_string(step));
        }
        require(actual.outputs.size() == expected.outputs.size() && actual.states == expected.states &&
                    actual.effects == expected.effects,
                "State optimization changed named state or side effects at evaluation " + std::to_string(step));
        require(changes(actual.rounds) == changes(expected.rounds),
                "State optimization changed observed round-end state at evaluation " + std::to_string(step));
        if (step == 0) {
            require(number(actual, "never_written") == 0x35 && number(actual, "different_init") == 0 &&
                        number(actual, "equal_a") == 0 && number(actual, "unequal_a") == 0x88,
                    "Initial state semantics were not exercised");
        } else if (step == 3) {
            require(number(actual, "different_init") == 0x35 && number(actual, "interleaved") == b &&
                        number(actual, "restore") == ((a & 0xf0) | 0x05), "Reset or mask priority was not exercised");
        } else if (step == 7) {
            require(number(actual, "priority") == b && number(actual, "exclusive") == b,
                    "Overlapping enables did not exercise last-writer priority");
        }
    }
}

void checkStateOptimizations()
{
    Design baseline;
    makeStateGraph(baseline);
    const auto count = [](const Graph& graph, std::string_view feature) {
        return std::get<int64_t>(graph.metadata("f54.state." + std::string(feature)).value_or(int64_t{0}));
    };
    const auto group = [](const Graph& graph, std::string_view writer) {
        return readAttribute<int64_t>(graph, graph.findOperation(writer), simplify::writeGroupAttr);
    };
    const auto writers = [](const Graph& graph, std::string_view name) {
        return std::ranges::count_if(graph.operations(), [&](OperationId id) {
            return wolvrix::lib::dialect::grhsim::isWriter(graph.opKind(id)) &&
                   readAttribute<std::string>(graph, id, "regSymbol") == name;
        });
    };
    Design optimized;
    makeStateGraph(optimized);
    require(run(optimized, "grhsim-simplify-state"), "State pass made no changes");
    run(optimized, "grhsim-simplify-verify");
    auto& graph = *optimized.findGraph("dut");
    require(writers(graph, "priority") == 1 && writers(graph, "exclusive") == 1 &&
                writers(graph, "same_mask") == 1 && writers(graph, "interleaved") == 3 &&
                writers(graph, "restore") == 2 && count(graph, "coalesce") >= 3 &&
                count(graph, "mutually-exclusive") > 0,
            "Write merging missed matching gates or changed an ordered overlap");
    require(!graph.findOperation("hold_mux") && !graph.findOperation("identity_write") &&
                count(graph, "self-hold") > 0 && count(graph, "identity") > 0,
            "Self-hold or identity did not simplify");
    require(!graph.findOperation("never_written") && !graph.findOperation("constant_after_reset") &&
                graph.findOperation("different_init") && count(graph, "invariant") >= 2,
            "Invariant-state removal mishandled reset and initial values");
    require(!graph.findOperation("unused_register") && !graph.findOperation("unused_memory") &&
                !graph.findOperation("unused_register_write") && !graph.findOperation("unused_memory_write") &&
                graph.findOperation("memory") && graph.findOperation("named_probe") &&
                graph.findOperation("task_only") && graph.findOperation("dpi_only") && count(graph, "unread") >= 2,
            "Unread-state removal missed dead storage or removed observed storage");
    require(static_cast<bool>(graph.findOperation("equal_a")) != static_cast<bool>(graph.findOperation("equal_b")) &&
                graph.findOperation("unequal_a") && count(graph, "duplicate") > 0,
            "Duplicate-state removal ignored matching or differing initialization");
    const auto shared = group(graph, "group_write_a");
    require(shared && shared == group(graph, "group_write_b") && shared != group(graph, "group_write_other_gate") &&
                shared != group(graph, "group_write_other_enable") && count(graph, "groups") > 0 &&
                count(graph, "grouped-writes") >= 2,
            "Write grouping did not distinguish the event gate and enable");
    require(count(graph, "before.states") > count(graph, "after.states") &&
                count(graph, "before.writes") > count(graph, "after.writes") &&
                graph.metadata("f54.state.before.c-op") == AttributeValue(simplify::evaluateModel(*baseline.findGraph("dut"), 4)) &&
                graph.metadata("f54.state.after.c-op") == AttributeValue(simplify::evaluateModel(graph, 4)),
            "State pass model did not record the graph before and after rewriting");

    Design serial;
    makeStateGraph(serial);
    run(serial, "grhsim-simplify-state", {}, 1);
    const auto serialJson = StoreJson{}.storeToString(serial);
    require(serialJson && serialJson == StoreJson{}.storeToString(optimized),
            "State optimization depends on the thread count");
    compareStateSchedules(baseline, optimized);

    for (const auto& [option, feature] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
             {"-coalesce=0", "coalesce"}, {"-self-hold=0", "self-hold"}, {"-identity=0", "identity"}, {"-invariant=0", "invariant"},
             {"-unread=0", "unread"}, {"-duplicate=0", "duplicate"}, {"-groups=0", "groups"}}) {
        Design disabled;
        makeStateGraph(disabled);
        run(disabled, "grhsim-simplify-state", {option});
        const auto& unchanged = *disabled.findGraph("dut");
        require(count(unchanged, feature) == 0, "Disabled state feature fired: " + std::string(feature));
        if (feature == "groups") require(!group(unchanged, "group_write_a"), "Disabled write group was annotated");
        Design reference;
        makeStateGraph(reference);
        compareStateSchedules(reference, disabled);
    }

    Design untouched;
    makeStateGraph(untouched);
    require(!run(untouched, "grhsim-simplify-state", {"-coalesce=0", "-self-hold=0", "-identity=0",
                "-invariant=0", "-unread=0", "-duplicate=0", "-groups=0"}), "Fully disabled state pass changed the graph");
    Design reference;
    makeStateGraph(reference);
    compareStateSchedules(reference, untouched);
}

void checkWriteSideEffect()
{
    Design before;
    Design after;
    for (auto* design : {&before, &after}) {
        StateFixture fixture(*design);
        auto& graph = fixture.graph;
        const auto clock = fixture.input("clock");
        const auto data = fixture.input("data", fixture.byte);
        const auto one = fixture.literal("true", fixture.bit, "1'h1");
        const auto zero = fixture.literal("zero", fixture.byte, "8'h0");
        fixture.reg("q");
        const auto state = fixture.read("q");
        fixture.write("first", "q", 0, {one, data, clock});
        fixture.write("last", "q", 1, {one, zero, clock});
        const auto display = fixture.op(grh::op::systemTask, "display_q", {one, state});
        graph.setAttr(display, "name", std::string("display"));
        graph.setAttr(display, "procKind", std::string("always_comb"));
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-activity"})
            run(*design, pass);
    }
    run(after, "grhsim-simplify-state");
    auto& original = *before.findGraph("dut");
    auto& optimized = *after.findGraph("dut");
    require(optimized.findOperation("first") && optimized.findOperation("last"),
            "Coalescing removed a write that activates an unclocked effect");
    auto originalSchedule = makeSchedule(original);
    auto optimizedSchedule = makeSchedule(optimized);
    grhsim_test::ScheduleInterpreter reference(before, original, originalSchedule, {"q"});
    grhsim_test::ScheduleInterpreter candidate(after, optimized, optimizedSchedule, {"q"});
    for (uint64_t step = 0; step < 4; ++step) {
        const std::map<std::string, uint64_t> inputs{{"clock", step % 2}, {"data", 0xa5}};
        const auto expected = reference.eval(inputs);
        const auto actual = candidate.eval(inputs);
        require(actual.outputs == expected.outputs && actual.states == expected.states && actual.effects == expected.effects,
                "State write changed the unclocked system task observation");
    }
}

void checkWriteEventReplay(bool unread)
{
    Design before;
    Design after;
    for (auto* design : {&before, &after}) {
        StateFixture fixture(*design);
        auto& graph = fixture.graph;
        const auto clock = fixture.input("clock");
        const auto gate = fixture.input("gate");
        const auto enabled = fixture.literal("enabled", fixture.bit, "1'h1");
        const auto one = fixture.literal("one", fixture.byte, "8'h1");
        fixture.reg("q");
        fixture.write("first", "q", 0, {enabled, one, clock});
        if (!unread) {
            fixture.read("q");
            const auto zero = fixture.literal("zero", fixture.byte, "8'h0");
            fixture.write("last", "q", 1, {enabled, zero, clock});
        }

        const auto foreign = fixture.op(grh::op::dpicImport, "drive_clock", {});
        graph.setAttr(foreign, "argsName", std::vector<std::string>{"clock_value"});
        graph.setAttr(foreign, "argsDirection", std::vector<std::string>{"input"});
        graph.setAttr(foreign, "argsWidth", std::vector<int64_t>{1});
        graph.setAttr(foreign, "argsSigned", std::vector<bool>{false});
        graph.setAttr(foreign, "hasReturn", true);
        graph.setAttr(foreign, "returnWidth", int64_t{1});
        const auto returned = graph.createTemporaryValue(fixture.bit);
        const auto call = fixture.op(grh::op::dpicCall, "return_clock", {enabled, enabled, clock}, returned);
        graph.setAttr(call, "targetImportSymbol", std::string("drive_clock"));
        graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
        const auto generated = graph.createTemporaryValue(fixture.bit);
        fixture.op(grh::op::bitAnd, "gated_return", {returned, gate}, generated);
        fixture.reg("captured");
        fixture.read("captured");
        fixture.write("capture", "captured", 0, {enabled, one, generated});

        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-activity"})
            run(*design, pass);
    }
    run(after, "grhsim-simplify-state");
    auto& original = *before.findGraph("dut");
    auto& optimized = *after.findGraph("dut");
    auto originalSchedule = makeSchedule(original);
    auto optimizedSchedule = makeSchedule(optimized);
    grhsim_test::ScheduleInterpreter reference(before, original, originalSchedule, {"captured"});
    grhsim_test::ScheduleInterpreter candidate(after, optimized, optimizedSchedule, {"captured"});
    const auto returnArgument = [](std::string_view, std::span<const slang::SVInt> arguments) {
        return std::vector<slang::SVInt>{arguments.front()};
    };
    reference.setDpiCallback(returnArgument);
    candidate.setDpiCallback(returnArgument);
    for (uint64_t clock = 0; clock <= 1; ++clock) {
        const std::map<std::string, uint64_t> inputs{{"clock", clock}, {"gate", 1}};
        const auto expected = reference.eval(inputs);
        const auto actual = candidate.eval(inputs);
        require(slang::SVInt::fromString(expected.outputs.at("captured")).as<uint64_t>() == clock,
                "The reference did not sample the derived DPI clock in the same evaluation");
        require(actual.outputs == expected.outputs && actual.states == expected.states && actual.effects == expected.effects,
                unread ? "Removing unread state lost a DPI event replay" : "Coalescing writes lost a DPI event replay");
    }
}

void checkUnreadWithInitialTask()
{
    Design before;
    Design after;
    for (auto* design : {&before, &after}) {
        StateFixture fixture(*design);
        auto& graph = fixture.graph;
        const auto clock = fixture.input("clock");
        const auto data = fixture.input("data", fixture.byte);
        const auto enabled = fixture.literal("enabled", fixture.bit, "1'b1");
        fixture.reg("unused");
        fixture.write("write_unused", "unused", 0, {enabled, data, clock});
        graph.bindOutputPort("out", data);
        const auto display = fixture.op(grh::op::systemTask, "startup_display", {enabled, data});
        graph.setAttr(display, "name", std::string("display"));
        graph.setAttr(display, "procKind", std::string("initial"));
        graph.setAttr(display, "hasTiming", false);
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-activity"})
            run(*design, pass);
    }
    run(after, "grhsim-simplify-state");
    auto& original = *before.findGraph("dut");
    auto& optimized = *after.findGraph("dut");
    require(!optimized.findOperation("unused") && !optimized.findOperation("write_unused"),
            "An unconditional initial task prevented removal of unread state");
    auto originalSchedule = makeSchedule(original);
    auto optimizedSchedule = makeSchedule(optimized);
    grhsim_test::ScheduleInterpreter reference(before, original, originalSchedule, {});
    grhsim_test::ScheduleInterpreter candidate(after, optimized, optimizedSchedule, {});
    for (uint64_t step = 0; step < 4; ++step) {
        const std::map<std::string, uint64_t> inputs{{"clock", step % 2}, {"data", 0xa5 + step}};
        const auto expected = reference.eval(inputs);
        const auto actual = candidate.eval(inputs);
        require(expected.effects.size() == (step == 0 ? 1 : 0), "The reference did not run the initial task exactly once");
        require(actual.outputs == expected.outputs && actual.effects == expected.effects,
                "Unread-state removal changed the initial task observation");
    }
}

void checkFixedPointInterface()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const auto input = value(graph, "input");
    const auto left = value(graph, "left");
    const auto right = value(graph, "right");
    const auto q = value(graph, "q");
    const auto r = value(graph, "r");
    graph.bindInputPort("input", input);
    graph.bindOutputPort("q", q);
    const auto create = [&](OperationKind kind, std::string_view name, ValueId result,
                            std::initializer_list<ValueId> inputs) {
        const auto operation = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto operand : inputs) graph.addOperand(operation, operand);
        graph.addResult(operation, result);
    };
    create(grh::op::assign, "copy_left", left, {input});
    create(grh::op::assign, "copy_right", right, {input});
    create(grh::op::bitAnd, "drive_q", q, {r, left});
    create(grh::op::bitOr, "drive_r", r, {q, right});
    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-activity"})
        run(design, pass);
    const auto operations = graph.operations();
    const auto fixed = std::ranges::find_if(operations, [&](OperationId id) { return graph.opKind(id) == simplify::fixedPoint; });
    require(fixed != operations.end(), "Expected a contracted true combinational loop");
    const auto unit = *fixed;
    const auto operands = graph.opOperands(unit);
    require(operands.size() == 2 && operands[0] != operands[1], "Expected two distinct fixed-point inputs");
    const auto before = std::vector<ValueId>(operands.begin(), operands.end());
    for (const auto pass : {"grhsim-simplify-eliminate", "grhsim-simplify-share", "grhsim-simplify-cheapen",
                            "grhsim-simplify-state", "grhsim-simplify-verify"})
        run(design, pass);
    require(std::ranges::equal(graph.opOperands(unit), before), "Optimization changed the fixed-point interface");
}
} // namespace

int main()
{
    try {
        checkModelAndElimination();
        checkBadGraph();
        checkModelGate();
        checkProjection();
        checkOptimizations();
        checkStateOptimizations();
        checkWriteSideEffect();
        checkWriteEventReplay(false);
        checkWriteEventReplay(true);
        checkUnreadWithInitialTask();
        checkFixedPointInterface();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
