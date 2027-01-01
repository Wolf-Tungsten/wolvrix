#include "core/attributes.hpp"
#include "core/load.hpp"
#include "core/op_definition.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "dialect/grhsim/packed_logic.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/pass_factory.hpp"

#include "grhsim_partition_interpreter.hpp"
#include "grhsim_state_fixture.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <map>
#include <ranges>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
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
         std::size_t threads = 4, std::optional<bool> keepDeclared = std::nullopt)
{
    const auto threadOption = "-threads=" + std::to_string(threads);
    std::vector<std::string_view> arguments{threadOption};
    arguments.insert(arguments.end(), options.begin(), options.end());
    std::string error;
    auto pass = transform::makePass(name, arguments, error);
    require(static_cast<bool>(pass), error);
    PassManager manager;
    manager.options().keepDeclaredSymbols = keepDeclared;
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

void checkSimplifyOptions()
{
    std::string error;
    const auto parse = [&](std::string_view pass, std::initializer_list<std::string_view> arguments) {
        error.clear();
        return transform::makePass(pass, arguments, error);
    };
    constexpr auto hold = "grhsim-simplify-p8-hold";
    require(parse(hold, {"-h1=0", "-h23=1", "-max-overrides=4"}) != nullptr, "valid hold options rejected");
    require(!parse(hold, {"-zero-cmp-only=0"}) && error.find("-zero-cmp-only") != std::string::npos,
            "accepted obsolete hold option");
    require(!parse(hold, {"-max-overrides=5"}), "accepted excessive hold depth");
    require(!parse(hold, {"-h23=1", "-h23=0"}), "accepted duplicate hold option");
    require(parse("grhsim-simplify-wordmatch", {"-mode=safe", "-sharing=private"}) != nullptr,
            "valid wordmatch options rejected");
    require(!parse("grhsim-simplify-wordmatch", {"-mode=invalid"}), "accepted unknown wordmatch mode");
    require(!parse("grhsim-simplify-two-state-map", {"-simplify-leaves"}), "accepted flat leaf processing");
    require(!parse("grhsim-simplify-two-state-map", {"-all-graphs", "-simplify-leaves", "-logic-domain=4state"}),
            "accepted four-state leaf processing");
    require(!parse("grhsim-simplify-cheapen", {"-compact-sparse", "-compact-sparse"}), "accepted duplicate compaction");
    require(parse("grhsim-simplify-state", {"-bitplanes=1"}) != nullptr, "valid bitplanes option rejected");
    require(parse("grhsim-simplify-state", {"-bitplanes=1", "-groups=1"}) != nullptr,
            "bitplanes with write-group annotation rejected");
    require(!parse("grhsim-simplify-state", {"-bitplanes=1", "-coalesce=1"}),
            "accepted conflicting state rewrite with -bitplanes=1");
    require(!parse("grhsim-simplify-state", {"-bitplanes=1", "-unread-pairs=1"}),
            "accepted conflicting -unread-pairs=1 with -bitplanes=1");
}

void checkParallelDemands()
{
    // Roots on both sides of the traversal block boundary share a producer.
    // Keep enough peers for a parallel level and give just one the maximum.
    Design design;
    auto& graph = design.createGraph("dut");
    const auto input = [&](std::string_view name) {
        const auto v = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, 64, false, LogicDomain::TwoState, {}});
        graph.bindInputPort(name, v);
        return v;
    };
    const auto add = graph.createTemporaryOperation(grh::op::add);
    graph.addOperand(add, input("a"));
    graph.addOperand(add, input("b"));
    const auto sum = graph.createTemporaryValue({ValueType::Logic, 64, false, LogicDomain::TwoState, {}});
    graph.addResult(add, sum);
    std::vector<OperationId> expected{add};
    for (int i = 0; i < 9216; ++i) {
        const auto slice = graph.createTemporaryOperation(grh::op::sliceStatic);
        const int width = i % 8 ? 61 : i == 8200 ? 47 : 13;
        const auto result = graph.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
        graph.addOperand(slice, sum);
        graph.addResult(slice, result);
        graph.setAttr(slice, "sliceStart", int64_t{0});
        graph.setAttr(slice, "sliceEnd", int64_t{width - 1});
        if (i % 8 == 0) {
            graph.bindOutputPort("out_" + std::to_string(i), result);
            expected.push_back(slice);
        }
    }
    require(simplify::eliminateDeadCode(graph, 4) && std::ranges::equal(graph.operations(), expected),
            "Dead-code traversal lost a shared producer or changed operation order");
    require(simplify::cheapenGraph(graph, 4, false) && graph.valueWidth(sum) == 47,
            "Parallel consumers failed to preserve the maximum live demand");
    require(graph.validateUseLists().empty(), "Parallel rewrites corrupted use lists");
}

void checkArithmeticPrefixes()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    auto input = [&](std::string_view name, int32_t width, bool sign = false) {
        const auto v = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, width, sign, LogicDomain::TwoState, {}});
        graph.bindInputPort(name, v);
        return v;
    };
    auto make = [&](OperationKind kind, int32_t width, std::initializer_list<ValueId> args) {
        const auto op = graph.createTemporaryOperation(kind);
        const auto v = graph.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
        for (auto arg : args) graph.addOperand(op, arg);
        graph.addResult(op, v);
        return v;
    };
    auto output = [&](std::string_view name, ValueId v, int64_t low, int32_t size) {
        const auto result = make(grh::op::sliceStatic, size, {v});
        graph.setAttr(graph.valueDef(result), "sliceStart", low);
        graph.setAttr(graph.valueDef(result), "sliceEnd", low + size - 1);
        graph.bindOutputPort(name, result);
    };
    const auto a = input("a", 64);
    const auto b = input("b", 64);
    const auto zero = make(grh::op::constant, 1, {});
    graph.setAttr(graph.valueDef(zero), "constValue", std::string("1'h0"));
    const auto x = make(grh::op::concat, 65, {zero, a});
    const auto y = make(grh::op::concat, 65, {zero, b});
    const auto padded = make(grh::op::concat, 66, {zero, zero, a});
    graph.bindOutputPort("padded", padded);
    const auto signedPad = make(grh::op::concat, 9, {zero, input("signed_data", 8, true)});
    graph.bindOutputPort("signed_pad", signedPad);
    const auto sum = make(grh::op::add, 65, {x, y});
    const auto diff = make(grh::op::sub, 65, {x, y});
    const auto shift = make(grh::op::shl, 65, {x, b});
    const auto unsafe = make(grh::op::mul, 65, {a, input("s", 8, true)});
    const auto carry = make(grh::op::add, 65, {a, b});
    const auto inner = make(grh::op::add, 65, {x, y});
    const auto low = make(grh::op::sliceStatic, 64, {inner});
    graph.setAttr(graph.valueDef(low), "sliceStart", int64_t{0});
    graph.setAttr(graph.valueDef(low), "sliceEnd", int64_t{63});
    const auto extended = make(grh::op::concat, 65, {zero, low});
    const auto outer = make(grh::op::add, 65, {extended, y});
    const auto view = make(grh::op::assign, 65, {outer});
    auto chain = view;
    for (int i = 0; i < 20; ++i) chain = make(grh::op::bitOr, 65, {chain, x});
    output("chain", chain, 0, 64);
    const auto field = make(grh::op::sub, 65, {x, y});
    const auto packed = make(grh::op::concat, 130, {field, x});
    output("packed", packed, 64, 8);
    const auto distance = make(grh::op::add, 65, {x, y});
    output("by_sum", make(grh::op::shl, 65, {x, distance}), 0, 32);
    output("sum", sum, 0, 64);
    output("lo", diff, 0, 32);
    output("hi", diff, 32, 32);
    output("shift", shift, 0, 31);
    output("product", unsafe, 0, 64);
    output("carry", carry, 64, 1);
    output("low", carry, 0, 3);
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    run(design, "grhsim-simplify-cheapen");
    require(graph.opKind(graph.valueDef(padded)) == grh::op::assign &&
            readAttribute<bool>(graph, graph.valueDef(padded), "grhsim.zeroExtend") == true &&
            graph.opOperands(graph.valueDef(padded)).front() == a &&
            graph.opKind(graph.valueDef(signedPad)) == grh::op::concat,
            "Only unsigned padding can become a widening assign");
    require(graph.valueWidth(inner) == 64 && graph.valueWidth(outer) == 64 &&
            graph.valueWidth(chain) == 64 && graph.valueWidth(field) == 7 && graph.valueWidth(distance) == 65,
            "One pass must propagate through views and concat offsets while preserving shift amounts");
    require(graph.valueWidth(sum) == 64 && !graph.valueSigned(sum) &&
            std::ranges::equal(graph.opOperands(graph.valueDef(sum)), std::array{a, b}),
            "The dead carry and both zero extensions should disappear");
    require(graph.valueWidth(diff) == 64 && graph.valueUsers(diff).size() == 2,
            "Both halves should use one narrow difference");
    require(graph.valueWidth(shift) == 31 && graph.opOperands(graph.valueDef(shift))[1] == b,
            "Left shift narrowing lost high distance bits");
    require(graph.valueWidth(unsafe) == 65 && graph.valueWidth(carry) == 65,
            "Signed extension and a live carry must survive");
    run(design, "grhsim-simplify-verify");
    PassManager manager;
    std::string error;
    manager.addPass(transform::makePass("grh.verify", {}, error));
    PassDiagnostics diagnostics;
    require(manager.run(design, diagnostics).success, "Dialect verification failed after narrowing");
}

void checkHierarchicalSimplification()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    graph.setMetadata("firrtl.version", std::string("4.0.0"));
    auto source = value(graph, "z");
    graph.bindInputPort("z", source);
    graph.bindInputPort("a", value(graph, "a"));
    for (const auto name : {"first", "second", "third", "out"}) {
        const auto result = value(graph, name);
        const auto copy = graph.createTemporaryOperation(grh::op::assign);
        graph.addOperand(copy, source);
        graph.addResult(copy, result);
        source = result;
    }
    graph.bindOutputPort("out", source);
    auto flat = design.clone();
    for (const auto mode : {"unproven", "annotated", "protected"}) {
        auto skipped = design.clone();
        auto& module = *skipped.findGraph("dut");
        const std::string_view policy(mode);
        if (policy == "annotated") module.getOrCreateSemanticTree("source", "dut", "dut");
        if (policy != "unproven") module.markLocalCyclesChecked();
        run(skipped, "grhsim-simplify-two-state-map", {"-all-graphs", "-simplify-leaves"}, 1, policy == "protected");
        require(module.operations().size() == 4, "Leaf processing bypassed a safety guard");
    }
    graph.markLocalCyclesChecked();
    run(design, "grhsim-simplify-two-state-map", {"-all-graphs", "-simplify-leaves"}, 1, false);
    require(graph.operations().size() == 1 && graph.opOperands(graph.operations().front()).front() == graph.findValue("z"),
            "Leaf aliases were not forwarded to the input port");
    auto& top = *flat.findGraph("dut");
    run(flat, "grhsim-simplify-two-state-map");
    run(flat, "grhsim-simplify-import");
    run(flat, "grhsim-simplify-normalize");
    run(flat, "grhsim-simplify-cheapen", {"-compact-sparse"}, 1, false);
    require(top.operations().size() == 1 && top.operations().front().index == 1 &&
            top.inputPorts().front().name == "z" && top.inputPorts().back().name == "a" &&
            top.outputPorts().front().value == top.findValue("out") &&
            top.valueDef(top.findValue("out")) == top.operations().front(), "Compaction changed the port ABI or driver");
    run(flat, "grhsim-simplify-verify");
    top.freeze();
    require(top.inputPorts().front().name == "a", "Rewrite compaction disabled canonical freeze");
}

void checkElimination()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    graph.bindInputPort("in", value(graph, "in"));
    const auto output = value(graph, "out");
    constant(graph, "drive_out", output);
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
    run(design, "grhsim-simplify-fold");
    require(!graph.findValue("orphan") && !graph.findOperation("drive_orphan"), "Dead code remains");
    require(graph.findOperation("dpi_decl") == declaration && graph.findOperation("print") == task &&
            graph.findValue("unused") == dead && graph.findValue("visible") == visible &&
            graph.findValue("external_port") == external &&
            graph.inputPortValue("in") && graph.outputPortValue("out"), "A liveness root was removed");
    for (const auto name : {"grhsim-simplify-share", "grhsim-simplify-cheapen", "grhsim-simplify-state",
                            "grhsim-simplify-verify"})
        run(design, name);
    require(!run(design, "grhsim-stats", {"-part=simplify"}), "Statistics changed the graph");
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
    const auto cycle = simplify::verifyGraph(graph, 4);
    require(std::ranges::any_of(cycle, [](const auto& message) {
        return message.find("feedback_op") != std::string::npos && message.find("cycle") != std::string::npos;
    }), "A cycle was accepted or its operation was not identified");
}

void checkDeadOperationBatch()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const auto output = value(graph, "out");
    constant(graph, "drive_out", output);
    graph.bindOutputPort("out", output);
    const auto orphan = value(graph, "orphan");
    constant(graph, "drive_orphan", orphan);
    value(graph, "unwritten");

    const auto input = value(graph, "source");
    graph.bindInputPort("source", input);
    const auto first = value(graph, "first");
    const auto second = value(graph, "second");
    const auto third = value(graph, "third");
    const auto invert = [&](ValueId arg, ValueId result) {
        const auto op = graph.createTemporaryOperation(grh::op::bitNot);
        graph.addOperand(op, arg);
        graph.addResult(op, result);
    };
    invert(second, third);
    invert(input, first);
    invert(first, second);
    graph.bindOutputPort("forward", third);
    run(design, "grhsim-simplify-import");
    require(run(design, "grhsim-simplify-fold", {"-require-dead-operation"}),
            "A dead operation batch was skipped");
    require(!graph.findOperation("drive_orphan") && !graph.findValue("orphan") && !graph.findValue("unwritten"),
            "A dead operation batch did not remove all dead entities");
    require(graph.findValue("first") == first && graph.findValue("second") == second &&
            graph.valueDef(first) && graph.valueDef(second), "Elimination lost a forward reference");

    const auto spare = value(graph, "spare");
    const auto revision = design.revision();
    require(!run(design, "grhsim-simplify-fold", {"-require-dead-operation"}) &&
            revision == design.revision() && graph.findValue("spare") == spare,
            "A value-only batch was applied with the dead-operation requirement");
    require(run(design, "grhsim-simplify-fold") && !graph.findValue("spare"),
            "Default elimination did not apply a value-only batch");
}

void checkUnsignedZeroComparison()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const auto input = [&](std::string_view name, bool sign, LogicDomain domain) {
        const auto v = graph.createValue(graph.internSymbol(name), {ValueType::Logic, 97, sign, domain, {}});
        graph.bindInputPort(name, v);
        return v;
    };
    const auto x = input("x", false, LogicDomain::TwoState);
    const auto s = input("s", true, LogicDomain::TwoState);
    const auto z = input("z", false, LogicDomain::FourState);
    const auto zero = [&](bool sign) {
        const auto v = graph.createTemporaryValue({ValueType::Logic, 8, sign, LogicDomain::TwoState, {}});
        const auto op = graph.createTemporaryOperation(grh::op::constant);
        graph.addResult(op, v);
        graph.setAttr(op, "constValue", std::string("8'h0"));
        return v;
    };
    const auto u0 = zero(false), s0 = zero(true);
    const auto compare = [&](std::string_view name, OperationKind kind, ValueId a, ValueId b) {
        const auto op = graph.createTemporaryOperation(kind);
        const auto result = graph.createTemporaryValue({ValueType::Logic, 1, false, graph.valueDomain(a), {}});
        graph.addOperand(op, a);
        graph.addOperand(op, b);
        graph.addResult(op, result);
        graph.bindOutputPort(name, result);
        return op;
    };
    const auto lt = compare("lt", grh::op::lt, x, u0);
    const auto ge = compare("ge", grh::op::ge, x, u0);
    const auto gt = compare("gt", grh::op::gt, s0, x);
    const auto le = compare("le", grh::op::le, u0, s);
    const auto signedLt = compare("signed_lt", grh::op::lt, s, s0);
    const auto maybeZero = compare("nonpositive", grh::op::le, x, u0);
    const auto fourState = compare("four_state", grh::op::ge, z, u0);
    run(design, "grhsim-simplify-import");
    const auto size = graph.operations().size();
    require(run(design, "grhsim-simplify-fold", {"-require-dead-operation"}) && graph.operations().size() == size,
            "An in-place range fold must count as a change with all producers live");
    for (const auto op : {lt, ge, gt, le}) {
        require(graph.opKind(op) == grh::op::constant && graph.opOperands(op).empty() &&
                readAttribute<std::string>(graph, op, "constValue") == (op == ge || op == le ? "1'h1" : "1'h0"),
                "Wrong unsigned comparison at the lower bound");
    }
    require(graph.opKind(signedLt) == grh::op::lt && graph.opKind(maybeZero) == grh::op::le &&
            graph.opKind(fourState) == grh::op::ge && !run(design, "grhsim-simplify-fold"),
            "Signed, four-state or data-dependent comparisons must survive");
}

void checkProjection()
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const auto signal = graph.createValue(graph.internSymbol("signal"), 7, true, ValueType::Logic, {},
                                          LogicDomain::FourState);
    graph.bindInputPort("signal", signal);
    require(run(design, "grhsim-simplify-two-state"), "Stage-one projection skipped four-state logic");
    const auto type = graph.valueLogicalType(signal);
    require(type.domain == LogicDomain::TwoState && type.width == 7 && type.isSigned,
            "Two-state projection altered the value geometry");
    require(!run(design, "grhsim-simplify-two-state"), "Two-state projection was not idempotent");
}

void checkFourStateMapping() {
    constexpr auto pass = "grhsim-simplify-two-state-map";
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const auto result = graph.createValue(4, false);
    const auto id = constant(graph, "literal", result);
    graph.setAttr(id, "constValue", std::string("4'b10xz"));
    graph.bindOutputPort("out", result);
    auto projected = design.clone();
    require(run(projected, pass, {"-logic-domain=2state"}), "No two-state projection");
    auto& two = *projected.findGraph("dut");
    const auto out = two.outputPorts().front().value;
    require(two.outputPorts().size() == 1 && two.valueDomain(out) == LogicDomain::TwoState &&
            readAttribute<std::string>(two, two.valueDef(out), "constValue") == "4'b10xz",
            "Default projection must retain the original literal and port layout");
    require(graph.valueDomain(result) == LogicDomain::FourState, "Mapping changed source graph");
    require(run(design, pass, {"-logic-domain=4state"}), "No four-state mapping");
    require(graph.outputPorts().size() == 2 && graph.outputPorts()[1].name == "out__bval", "Bad paired port");
    const auto shadow = graph.valueDef(graph.outputPorts()[1].value);
    require(readAttribute<std::string>(graph, id, "constValue") == "4'b1010" &&
            readAttribute<std::string>(graph, shadow, "constValue") == "4'b0011", "Lost unknown literal bits");
    for (auto v : graph.values())
        require(graph.valueDomain(v) == LogicDomain::TwoState, "Residual four-state logic");
    require(!run(design, pass, {"-logic-domain=4state"}), "Mapping twice changed the graph");
    std::string error;
    const std::string_view invalid[]{"-logic-domain=invalid"};
    require(!transform::makePass(pass, invalid, error), "Invalid domain accepted");
    const std::string_view duplicate[]{"-logic-domain=4state", "-logic-domain=2state"};
    require(!transform::makePass(pass, duplicate, error), "Duplicate domain accepted");
    const std::string_view invalidVariant[]{"-logic-domain=4state", "-guarded-variant=bad"};
    require(!transform::makePass(pass, invalidVariant, error), "Invalid variant accepted");
    const std::string_view unpaired[]{"-guarded-variant=fast"};
    require(!transform::makePass(pass, unpaired, error), "Guarded two-state mapping accepted");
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
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"})
            run(*design, pass);
    }
    auto& before = *baseline.findGraph("dut");
    auto& after = *candidate.findGraph("dut");
    const auto initialOperations = after.operations().size();
    require(run(candidate, "grhsim-simplify-fold"), "Constant folding did not remove its producers");
    require(after.opKind(after.findOperation("fold_sum")) == grh::op::constant && !after.findOperation("two_op") &&
            !after.findOperation("three_op"), "Constant folding retained the original expression");
    require(run(candidate, "grhsim-simplify-share"), "CSE did not merge repeated expressions");
    require(!after.findOperation("right_xor") || !after.findOperation("left_xor"), "CSE retained both expressions");
    require(run(candidate, "grhsim-simplify-cheapen"), "Identity simplification made no progress");
    require(!after.findOperation("zero_mux") && !after.findOperation("or_zero"),
            "Identity simplification did not propagate through the alias chain in one pass");
    require(run(candidate, "grhsim-simplify-state"), "Writer normalization made no progress");
    while (run(candidate, "grhsim-simplify-fold") || run(candidate, "grhsim-simplify-share") ||
           run(candidate, "grhsim-simplify-cheapen") || run(candidate, "grhsim-simplify-state")) {}
    require(!after.findOperation("copy_selected") && !after.findOperation("select_data") &&
            !after.findOperation("slice") && !after.findOperation("or_zero"), "Redundant data operations remain");
    const auto out = after.findValue("out");
    require(!after.findOperation("named_output_copy") && !after.findValue("output_data") &&
            after.outputPortValue("out") == out && after.isDeclaredSymbol(after.valueSymbol(out)) &&
            after.valueDef(out) == after.findOperation("drive_out"), "Named copy forwarding lost the output identity");
    require(!after.findOperation("clock_copy") && !after.findValue("clock_alias"),
            "Redundant detector input copy survived");
    require(!after.findOperation("write_hold_mux") && !after.findOperation("guarded_write_mux") &&
            after.opOperands(after.findOperation("write_q"))[1] == after.inputPortValue("select"),
            "Writer normalization retained the hold or guarded mux");
    require(after.operations().size() < initialOperations, "Stage-one optimizations did not reduce the operation count");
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

using grhsim_test::StateFixture;

void checkBitplanes()
{
    for (const int width : {8, 17, 64}) {
        for (const bool reject : {false, true}) {
            Design design;
            StateFixture f(design);
            auto& g = f.graph;
            const LogicalType word{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
            const auto a = f.input("a", word), b = f.input("b", word);
            const auto clk = f.input("clk"), en = f.input("en");
            std::vector<std::string> expected;
            for (int j = width - 1; j >= 0; --j) {
                const auto name = "q" + std::to_string(j);
                expected.push_back(name);
                f.reg(name, j == width - 1 ? "1'b1" : "1'b0", f.bit);
                const auto q = g.createTemporaryValue(f.bit);
                g.setAttr(f.op(grh::op::registerReadPort, "r" + name, {}, q), "regSymbol", name);
                g.bindOutputPort(name, q);
                const auto slice = [&](ValueId src, std::string tag, int64_t bit) {
                    const auto value = g.createTemporaryValue(f.bit);
                    const auto op = f.op(grh::op::sliceStatic, tag + name, {src}, value);
                    g.setAttr(op, "sliceStart", bit);
                    g.setAttr(op, "sliceEnd", bit);
                    return value;
                };
                const auto x = slice(a, "x", j);
                const auto y = slice(b, "y", reject && !j ? 1 : j);
                const auto d = g.createTemporaryValue(f.bit);
                f.op(grh::op::bitXor, "d" + name, {x, y}, d);
                f.write("w" + name, name, 0, {en, d, clk});
                if (j == 3) {
                    expected.push_back("gap");
                    f.reg("gap");
                    f.read("gap");
                    f.write("wg", "gap", 0, {en, f.input("extra", f.byte), clk});
                }
            }
            run(design, "grhsim-simplify-import");
            run(design, "grhsim-simplify-normalize");
            const auto apply = [&] {
                return run(design, "grhsim-simplify-state", {"-bitplanes=1", "-coalesce=0",
                    "-self-hold=0", "-identity=0", "-invariant=0", "-duplicate=0", "-split-arrays=0",
                    "-unread=0", "-groups=0"}, 1, false);
            };
            apply();
            run(design, "grhsim-simplify-verify");
            const auto order = g.metadata("grhsim.bitplane.order");
            require(order.has_value() == !reject, "lane match");
            if (reject) continue;
            require(std::get<std::vector<std::string>>(*order) == expected, "logical order");
            unsigned planes = 0;
            for (auto op : g.operations()) {
                auto v = readAttribute<std::vector<std::string>>(g, op, "grhsim.bitplane.names");
                if (!v) continue;
                ++planes;
                require(v->size() == std::size_t(width), "plane width");
                for (int j = 0; j < width; ++j)
                    require((*v)[j] == "q" + std::to_string(j), "lane order");
                require(grh::stateInitSpec(g, op).front().value ==
                    std::to_string(width) + "'d" + std::to_string(uint64_t{1} << (width - 1)), "plane init");
            }
            require(planes == 1 && !apply(), "bitplane pass idempotence");
        }
    }
}

void checkBitplanesExtended()
{
    // 1. Multi-writer (3 ordered ports: one-hot eq decoder + masked clear + sync reset),
    //    uniform-select mux, nested binary concat tree, and inverted-leaf reductions.
    {
        Design design;
        StateFixture f(design);
        auto& g = f.graph;
        constexpr int W = 16;
        const LogicalType word16{ValueType::Logic, W, false, LogicDomain::TwoState, {}};
        const LogicalType addr5{ValueType::Logic, 5, false, LogicDomain::TwoState, {}};
        const auto clk = f.input("clk");
        const auto we = f.input("we");
        const auto clr = f.input("clr");
        const auto rst = f.input("rst");
        const auto mode = f.input("mode");
        const auto waddr = f.input("waddr", addr5);
        const auto din = f.input("din", word16);
        const auto clrMask = f.input("clr_mask", word16);
        const auto zero = f.literal("z1", f.bit, "1'b0");

        std::vector<ValueId> qVals(W);
        std::vector<ValueId> nqVals(W);
        for (int k = 0; k < W; ++k) {
            const auto name = "mod0$entries_" + std::to_string(k) + "_v";
            f.reg(name, (k & 1) ? "1'b1" : "1'b0", f.bit);
            const auto q = g.createTemporaryValue(f.bit);
            g.setAttr(f.op(grh::op::registerReadPort, "rq_" + std::to_string(k), {}, q), "regSymbol", name);
            qVals[k] = q;

            const auto nq = g.createTemporaryValue(f.bit);
            f.op(grh::op::bitNot, "nq_" + std::to_string(k), {q}, nq);
            nqVals[k] = nq;

            // One-hot enable: we & (waddr == k)
            const auto ck = f.literal("ck_" + std::to_string(k), addr5, "5'd" + std::to_string(k));
            const auto eqk = g.createTemporaryValue(f.bit);
            f.op(grh::op::eq, "eq_" + std::to_string(k), {waddr, ck}, eqk);
            const auto en0 = g.createTemporaryValue(f.bit);
            f.op(grh::op::bitAnd, "en0_" + std::to_string(k), {we, eqk}, en0);

            // Data: mux(mode, din[k], ~q_k)
            const auto db = g.createTemporaryValue(f.bit);
            const auto sOp = f.op(grh::op::sliceStatic, "sd_" + std::to_string(k), {din}, db);
            g.setAttr(sOp, "sliceStart", int64_t{k});
            g.setAttr(sOp, "sliceEnd", int64_t{k});
            const auto d0 = g.createTemporaryValue(f.bit);
            f.op(grh::op::mux, "dm_" + std::to_string(k), {mode, db, nq}, d0);

            // Masked clear enable: clr & clrMask[k]
            const auto cb = g.createTemporaryValue(f.bit);
            const auto scOp = f.op(grh::op::sliceStatic, "sc_" + std::to_string(k), {clrMask}, cb);
            g.setAttr(scOp, "sliceStart", int64_t{k});
            g.setAttr(scOp, "sliceEnd", int64_t{k});
            const auto en1 = g.createTemporaryValue(f.bit);
            f.op(grh::op::bitAnd, "en1_" + std::to_string(k), {clr, cb}, en1);

            f.write("w0_" + std::to_string(k), name, 0, {en0, d0, clk});
            f.write("w1_" + std::to_string(k), name, 1, {en1, zero, clk});
            f.write("w2_" + std::to_string(k), name, 2, {rst, zero, clk});
        }

        // Nested binary concat tree (MSB-first) assembling q15..q0
        std::vector<ValueId> level = qVals;
        int catIdx = 0;
        while (level.size() > 1) {
            std::vector<ValueId> next;
            for (std::size_t i = 0; i < level.size(); i += 2) {
                const int32_t nw = g.valueWidth(level[i]) + g.valueWidth(level[i + 1]);
                const LogicalType ty{ValueType::Logic, nw, false, LogicDomain::TwoState, {}};
                const auto v = g.createTemporaryValue(ty);
                f.op(grh::op::concat, "cat_" + std::to_string(catIdx++), {level[i + 1], level[i]}, v);
                next.push_back(v);
            }
            level = std::move(next);
        }
        g.bindOutputPort("packed_out", level.front());

        // Forward reduction trees: any_hi = OR(q8..q15), all_empty = AND(~q0..~q15)
        ValueId anyHi = qVals[8];
        for (int k = 9; k < W; ++k) {
            const auto v = g.createTemporaryValue(f.bit);
            f.op(grh::op::bitOr, "or_" + std::to_string(k), {anyHi, qVals[k]}, v);
            anyHi = v;
        }
        g.bindOutputPort("any_hi", anyHi);

        ValueId allEmpty = nqVals[0];
        for (int k = 1; k < W; ++k) {
            const auto v = g.createTemporaryValue(f.bit);
            f.op(grh::op::bitAnd, "and_" + std::to_string(k), {allEmpty, nqVals[k]}, v);
            allEmpty = v;
        }
        g.bindOutputPort("all_empty", allEmpty);

        run(design, "grhsim-simplify-import");
        run(design, "grhsim-simplify-normalize");
        const auto apply = [&] {
            return run(design, "grhsim-simplify-state", {"-bitplanes=1", "-coalesce=0",
                "-self-hold=0", "-identity=0", "-invariant=0", "-duplicate=0", "-split-arrays=0",
                "-unread=0", "-groups=0"}, 1, false);
        };
        require(apply(), "Expected multi-writer bitplane transpose to trigger");
        run(design, "grhsim-simplify-fold", {"-require-dead-operation"});
        run(design, "grhsim-simplify-verify");

        unsigned decls = 0, unmaskedW = 0, maskedW = 0, shls = 0, eqs = 0, concats = 0, redOrs = 0;
        std::vector<int64_t> orders;
        for (const auto op : g.operations()) {
            const auto k = g.opKind(op);
            if (k == grh::op::registerDecl) ++decls;
            else if (k == sim::op::registerWritePort) {
                ++unmaskedW;
                orders.push_back(readAttribute<int64_t>(g, op, "writerOrder").value_or(-1));
            } else if (k == sim::op::registerWriteMaskPort) {
                ++maskedW;
                orders.push_back(readAttribute<int64_t>(g, op, "writerOrder").value_or(-1));
            } else if (k == grh::op::shl) ++shls;
            else if (k == grh::op::eq) ++eqs;
            else if (k == grh::op::concat) ++concats;
            else if (k == grh::op::reduceOr) ++redOrs;
        }
        std::ranges::sort(orders);
        require(decls == 1, "Expected 16 multi-writer bits packed into 1 registerDecl");
        require(unmaskedW == 1 && maskedW == 2, "Expected 1 unmasked (reset) + 2 masked writers");
        require(orders == std::vector<int64_t>({0, 1, 2}), "writerOrder 0,1,2 must be preserved");
        require(shls >= 1 && eqs == 0, "Expected one-hot eq(waddr, k) collapsed to shl");
        require(concats == 0, "Expected nested binary concat tree collapsed directly to packed read");
        require(redOrs >= 3, "Expected reduceOr for 2 masked enables + forward reductions");
        require(!apply(), "Multi-writer bitplane pass must be strictly idempotent");
    }

    // 2. Scope isolation: identical cohorts in `modA` and `modB` MUST NOT merge across scopes.
    {
        Design design;
        StateFixture f(design);
        auto& g = f.graph;
        const LogicalType word8{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
        const auto clk = f.input("clk"), en = f.input("en");
        const auto a = f.input("a", word8), b = f.input("b", word8);
        for (const char* scope : {"modA", "modB"}) {
            for (int k = 0; k < 8; ++k) {
                const auto name = std::string(scope) + "$r_" + std::to_string(k);
                f.reg(name, "1'b0", f.bit);
                const auto q = g.createTemporaryValue(f.bit);
                g.setAttr(f.op(grh::op::registerReadPort, "rd_" + name, {}, q), "regSymbol", name);
                g.bindOutputPort(std::string(scope) + "_o" + std::to_string(k), q);
                const auto sa = g.createTemporaryValue(f.bit);
                const auto opA = f.op(grh::op::sliceStatic, "sa_" + name, {a}, sa);
                g.setAttr(opA, "sliceStart", int64_t{k});
                g.setAttr(opA, "sliceEnd", int64_t{k});
                const auto sb = g.createTemporaryValue(f.bit);
                const auto opB = f.op(grh::op::sliceStatic, "sb_" + name, {b}, sb);
                g.setAttr(opB, "sliceStart", int64_t{k});
                g.setAttr(opB, "sliceEnd", int64_t{k});
                const auto d = g.createTemporaryValue(f.bit);
                f.op(grh::op::bitXor, "dx_" + name, {sa, sb}, d);
                f.write("wr_" + name, name, 0, {en, d, clk});
            }
        }
        run(design, "grhsim-simplify-import");
        run(design, "grhsim-simplify-normalize");
        run(design, "grhsim-simplify-state", {"-bitplanes=1", "-coalesce=0",
            "-self-hold=0", "-identity=0", "-invariant=0", "-duplicate=0", "-split-arrays=0",
            "-unread=0", "-groups=0"}, 1, false);
        run(design, "grhsim-simplify-verify");
        unsigned planes = 0;
        for (const auto op : g.operations()) {
            const auto names = readAttribute<std::vector<std::string>>(g, op, "grhsim.bitplane.names");
            if (!names) continue;
            ++planes;
            require(names->size() == 8, "Each scope must form its own 8-bit plane, never merged across scopes");
        }
        require(planes == 2, "Expected 2 isolated 8-bit planes for modA and modB");
    }
}

void checkBitplaneMixedSortAndRepeatStateFreeze()
{
    // Regression for Astra P0-03 (strict weak ordering when mixing indexed and unindexed
    // 1-bit registers in the same scope) and P1-04 (second grhsim-simplify-state invocation
    // must not remove/orphan logical states recorded in grhsim.bitplane.order).
    Design design;
    StateFixture f(design);
    auto& g = f.graph;
    const auto clk = f.input("clk"), en = f.input("en");
    const auto zero = f.literal("zero", f.bit, "1'b0");
    // Mix indexed (r_0..r_9) and unindexed (alpha, beta, gamma) registers, plus an unused
    // register that a second simplify-state pass would try to delete if unguarded.
    const std::vector<std::string> names = {
        "r_0", "alpha", "r_1", "beta", "r_2", "gamma", "r_3", "r_4",
        "r_5", "delta", "r_6", "r_7", "r_8", "r_9", "eps", "zeta"
    };
    for (std::size_t idx = 0; idx < names.size(); ++idx) {
        const auto& name = names[idx];
        f.reg(name, "1'b0", f.bit);
        const auto q = g.createTemporaryValue(f.bit);
        g.setAttr(f.op(grh::op::registerReadPort, "rd_" + name, {}, q), "regSymbol", name);
        const auto d = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitNot, "inv_" + name, {q}, d);
        f.write("wr_" + name, name, 0, {en, d, clk});
        if (idx % 2 == 0) g.bindOutputPort("o_" + name, q);
    }
    // Add an extra constant-driven 1-bit state that would be folded on a second pass if not frozen.
    f.reg("const_orphan", "1'b0", f.bit);
    const auto cq = g.createTemporaryValue(f.bit);
    g.setAttr(f.op(grh::op::registerReadPort, "rd_const_orphan", {}, cq), "regSymbol", "const_orphan");
    f.write("wr_const_orphan", "const_orphan", 0, {en, zero, clk});
    g.bindOutputPort("o_const_orphan", cq);

    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    run(design, "grhsim-simplify-state", {"-bitplanes=1", "-coalesce=0",
        "-self-hold=0", "-identity=0", "-invariant=0", "-duplicate=0", "-split-arrays=0",
        "-unread=0", "-groups=0"}, 1, false);
    require(g.metadata("grhsim.bitplane.order").has_value(), "Expected grhsim.bitplane.order metadata");
    // Re-running grhsim-simplify-state with all state rewrites enabled must keep grhsim.bitplane.order valid.
    run(design, "grhsim-simplify-state", {"-bitplanes=1"}, 1, false);
    run(design, "grhsim-simplify-verify");
}

void checkLocalBitplaneRecovery()
{
    // Static reader-boundary isolation (internal vs output-cone vs event-clock gate)
    // and strict 16-lane masked width bound without external warm-start profiles.
    Design design;
    StateFixture f(design);
    auto& g = f.graph;
    const LogicalType word{ValueType::Logic, 32, false, LogicDomain::TwoState, {}};
    const auto clk = f.input("clk"), reset = f.input("reset"), mask = f.input("mask", word);
    const auto zero = f.literal("zero", f.bit, "1'b0");
    for (int bank = 0; bank < 3; ++bank) {
        for (int k = 0; k < 32; ++k) {
            const auto name = "q_" + std::to_string(bank * 32 + k);
            f.reg(name, "1'b0", f.bit);
            const auto q = g.createTemporaryValue(f.bit), en = g.createTemporaryValue(f.bit);
            g.setAttr(f.op(grh::op::registerReadPort, "r" + name, {}, q), "regSymbol", name);
            const auto slice = f.op(grh::op::sliceStatic, "s" + name, {mask}, en);
            g.setAttr(slice, "sliceStart", int64_t{k});
            g.setAttr(slice, "sliceEnd", int64_t{k});
            const auto next = g.createTemporaryValue(f.bit);
            f.op(grh::op::bitNot, "n" + name, {q}, next);
            f.write("w" + name, name, 0, {en, next, clk});
            f.write("z" + name, name, 1, {reset, zero, clk});
            if (bank == 1) g.bindOutputPort("out" + name, q);
            if (bank == 2) {
                const auto sink = "sink" + name;
                f.reg(sink, "1'b0", f.bit);
                f.write("w" + sink, sink, 0, {reset, zero, q});
            }
        }
    }
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    setenv("GRHSIM_WARMSTART_ISLAND_ASSIGN", "missing-profile", 1);
    run(design, "grhsim-simplify-state", {"-bitplanes=1", "-coalesce=0",
        "-self-hold=0", "-identity=0", "-invariant=0", "-duplicate=0", "-split-arrays=0",
        "-unread=0", "-groups=0"}, 1, false);
    unsetenv("GRHSIM_WARMSTART_ISLAND_ASSIGN");
    run(design, "grhsim-simplify-verify");
    std::array<unsigned, 3> fields{};
    for (auto op : g.operations()) {
        const auto names = readAttribute<std::vector<std::string>>(g, op, "grhsim.bitplane.names");
        if (!names) continue;
        const auto bank = std::stoul(names->front().substr(2)) / 32;
        for (const auto& name : *names)
            require(std::stoul(name.substr(2)) / 32 == bank, "mixed reader masks");
        require(names->size() == 16, "unsafe masked width");
        fields.at(bank) += names->size();
    }
    require(fields == std::array<unsigned, 3>{32, 32, 32}, "lost masked bank");
}

void checkPackedRegisters()
{
    Design design;
    StateFixture f(design);
    const auto clock = f.input("clock");
    const auto enable = f.input("enable");
    const auto other = f.input("other");
    for (int i = 0; i < 5; ++i) {
        const auto name = "r" + std::to_string(i);
        f.reg(name, "8'd" + std::to_string(i + 1));
        f.read(name);
        f.write("w" + name, name, 0, {i == 4 ? other : enable, f.input("d" + name, f.byte), clock});
    }
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    run(design, "grhsim-simplify-state", {"-pack-narrow=1"}, 2, false);
    run(design, "grhsim-simplify-verify");
    int declarations = 0;
    for (auto op : f.graph.operations()) {
        if (f.graph.opKind(op) != grh::op::registerDecl) continue;
        ++declarations;
        if (grh::stateLogicalType(f.graph, op).width == 32)
            require(grh::stateInitSpec(f.graph, op).front().value == "32'd67305985", "packed reset order");
    }
    require(declarations == 2 && f.graph.findOperation("r4"), "distinct predicate packed");
}

void checkMixedWidthFourStateMapping()
{
    // Build GRH directly. The SV and FIRRTL frontends normally widen the narrow
    // operand before mapping, which would hide a left-operand width dependency.
    const auto check = [](OperationKind kind, bool leftSigned, std::string leftBits,
                          bool rightSigned, std::string rightBits, uint64_t expectedA, uint64_t expectedB) {
        Design design;
        StateFixture f(design);
        auto& graph = f.graph;
        const LogicalType narrow{ValueType::Logic, 2, leftSigned, LogicDomain::FourState, {}};
        const LogicalType wide{ValueType::Logic, 5, rightSigned, LogicDomain::FourState, {}};
        const auto x = f.literal("narrow", narrow, std::move(leftBits));
        const auto y = f.literal("wide", wide, std::move(rightBits));
        auto type = wide;
        type.isSigned = leftSigned && rightSigned;
        const auto addOutput = [&](std::string_view name, ValueId lhs, ValueId rhs) {
            const auto result = graph.createTemporaryValue(type);
            f.op(kind, name, {lhs, rhs}, result);
            graph.bindOutputPort(name, result);
        };
        addOutput("xy", x, y);
        addOutput("yx", y, x);
        require(run(design, "grhsim-simplify-two-state-map", {"-logic-domain=4state"}), "Mapping skipped");
        for (const auto& port : graph.outputPorts())
            require(graph.valueSigned(port.value) == type.isSigned, "Mixed-width output changed signedness");
        for (const auto id : graph.operations()) {
            const auto error = verifyOpDefinition(graph, id);
            require(error.empty(), error);
        }
        const auto outputs = grhsim_test::Oracle(graph).eval({}).outputs;
        const auto bits = [&](const std::string& name) {
            // The oracle prints a negative sign outside the sized literal.
            const std::string_view literal = outputs.at(name);
            const bool negative = literal.starts_with('-');
            auto value = slang::SVInt::fromString(literal.substr(negative ? 1 : 0));
            if (negative) value = -value;
            value.setSigned(false);
            require(value.getBitWidth() == 5, "Mixed-width result lost high bits");
            return value.as<uint64_t>();
        };
        require(bits("xy") == expectedA && bits("yx") == expectedA, "Mixed-width value mismatch");
        require(bits("xy__bval") == expectedB && bits("yx__bval") == expectedB, "Mixed-width mask mismatch");
    };
    check(grh::op::bitOr, false, "2'b0x", false, "5'b10000", 17, 1);
    check(grh::op::bitOr, true, "2'sbx0", true, "5'sb00001", 31, 30);
    check(grh::op::bitAnd, true, "2'sbz1", true, "5'sb10101", 21, 20);
    check(grh::op::bitAnd, true, "2'sbz1", false, "5'b10111", 3, 2);

    // XNOR complements only known bits. Both operators consume Z as X.
    check(grh::op::bitXor, false, "2'b0x", false, "5'b10z10", 0b10111, 0b00101);
    check(grh::op::bitXnor, false, "2'b0x", false, "5'b10z10", 0b01101, 0b00101);
    // Sign extension copies a known one in A, or a high-impedance sign in B.
    check(grh::op::bitXor, true, "2'sb1x", true, "5'sb10z10", 0b01101, 0b00101);
    check(grh::op::bitXnor, true, "2'sb1x", true, "5'sb10z10", 0b10111, 0b00101);
    check(grh::op::bitXor, true, "2'sbz1", true, "5'sb10111", 0b11110, 0b11110);
    check(grh::op::bitXnor, true, "2'sbz1", true, "5'sb10111", 0b11111, 0b11110);
    // Either unsigned operand forces zero extension of both rails.
    check(grh::op::bitXor, true, "2'sbz1", false, "5'b10111", 0b10110, 0b00010);
    check(grh::op::bitXnor, true, "2'sbz1", false, "5'b10111", 0b01011, 0b00010);
    check(grh::op::bitXor, false, "2'b1z", true, "5'sbx1011", 0b11001, 0b10001);
    check(grh::op::bitXnor, false, "2'b1z", true, "5'sbx1011", 0b10111, 0b10001);
}

void checkMixedWidthComparisons()
{
    // The result is one bit, but the data and both masks must be compared
    // at the wider operand's width. Only RHS unknowns are wildcards.
    const auto check = [](bool narrowSigned, std::string x, bool wideSigned, std::string y,
                          char logical, char exact, char wildXY, char wildYX) {
        Design design;
        StateFixture f(design);
        auto& g = f.graph;
        const auto a = f.literal("x", {ValueType::Logic, 2, narrowSigned, LogicDomain::FourState, {}}, x);
        const auto b = f.literal("y", {ValueType::Logic, 5, wideSigned, LogicDomain::FourState, {}}, y);
        const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::FourState, {}};
        std::map<std::string, char> expected;
        const auto add = [&](std::string name, OperationKind eq, OperationKind ne, char xy, char yx) {
            for (const bool reverse : {false, true}) {
                const auto v = reverse ? yx : xy;
                for (const bool invert : {false, true}) {
                    const auto port = name + (reverse ? "_yx" : "_xy") + (invert ? "_ne" : "_eq");
                    const auto result = g.createTemporaryValue(bit);
                    f.op(invert ? ne : eq, port, {reverse ? b : a, reverse ? a : b}, result);
                    g.bindOutputPort(port, result);
                    expected[port] = !invert || v == 'x' ? v : (v == '1' ? '0' : '1');
                }
            }
        };
        add("logical", grh::op::eq, grh::op::ne, logical, logical);
        add("exact", grh::op::caseEq, grh::op::caseNe, exact, exact);
        add("wild", grh::op::wildcardEq, grh::op::wildcardNe, wildXY, wildYX);
        require(run(design, "grhsim-simplify-two-state-map", {"-logic-domain=4state"}), "Mapping skipped");
        for (const auto id : g.operations()) {
            const auto error = verifyOpDefinition(g, id);
            require(error.empty(), error);
        }
        const auto outputs = grhsim_test::Oracle(g).eval({}).outputs;
        const auto value = [&](const std::string& name) {
            return slang::SVInt::fromString(outputs.at(name)).as<uint64_t>();
        };
        for (const auto& [name, v] : expected)
            require(value(name) == (v != '0') && value(name + "__bval") == (v == 'x'),
                    "Mixed comparison mismatch for " + x + " " + name + " " + y);
    };
    check(false, "2'b0x", false, "5'b1000x", '0', '0', '0', '0');
    check(false, "2'b00", false, "5'bx0000", 'x', '0', '1', 'x');
    check(true, "2'sbz1", true, "5'sbzzzz1", 'x', '1', '1', '1');
    check(true, "2'sbz1", false, "5'bzzzz1", 'x', '0', '1', 'x');
    check(true, "2'sb1x", true, "5'sb1111z", 'x', '0', '1', '1');
}

void checkPackedWriteMask()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    auto byte = f.byte;
    byte.domain = LogicDomain::FourState;
    const auto clock = f.input("clock");
    const auto enable = f.input("enable");
    const auto mask = f.input("mask", f.byte);
    const auto data = f.input("data", byte);
    const auto state = f.reg("q", "8'b10xz_xz01", byte);
    const auto q = graph.createTemporaryValue(byte);
    graph.setAttr(f.op(grh::op::registerReadPort, "read", {}, q), "regSymbol", std::string("q"));
    graph.bindOutputPort("out", q);
    f.write("update", "q", 0, {enable, data, mask, clock}, grh::op::registerWriteMaskPort);

    require(run(design, "grhsim-simplify-two-state-map",
                {"-logic-domain=4state", "-randomize-initial-x=1", "-packed-logic=1"}),
            "Packed state mapping skipped");
    const auto args = graph.opOperands(graph.findOperation("update"));
    require(grh::stateLogicalType(graph, state).width == 16 && graph.valueWidth(args[1]) == 16 &&
            graph.valueWidth(args[2]) == 16, "Masked state and write port layouts disagree");
    const auto copy = graph.valueDef(args[2]);
    require(graph.opKind(copy) == grh::op::replicate && graph.opOperands(copy).front() == mask &&
            readAttribute<int64_t>(graph, copy, "rep") == 2,
            "A write mask must enable both physical bits for each selected logic bit");
}

void checkKnownStateMapping()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    auto byte = f.byte, bit = f.bit;
    byte.domain = bit.domain = LogicDomain::FourState;
    const auto clock = f.input("clock", bit);
    const auto data = f.input("data", byte);
    const auto enable = f.literal("enable", bit, "1'b1");
    const auto one = f.literal("one", byte, "8'd1");
    auto read = [&](std::string name) {
        f.reg(name, "8'h00", byte);
        const auto v = graph.createTemporaryValue(byte);
        graph.setAttr(f.op(grh::op::registerReadPort, name + "_read", {}, v), "regSymbol", name);
        graph.bindOutputPort(name + "_out", v);
        return v;
    };
    const auto q = read("counter");
    const auto next = graph.createTemporaryValue(byte);
    const auto add = f.op(grh::op::add, "increment", {q, one}, next);
    f.write("count", "counter", 0, {enable, next, clock});
    const auto first = read("first"), second = read("second");
    // Reverse order forces the analysis to follow state feedback.
    f.write("copy", "second", 0, {enable, first, clock});
    const auto selected = graph.createTemporaryValue(byte);
    f.op(grh::op::mux, "choose", {clock, data, second}, selected);
    f.write("load", "first", 0, {enable, selected, clock});
    const auto exact = graph.createTemporaryValue(bit);
    f.op(grh::op::caseEq, "same", {data, one}, exact);
    graph.bindOutputPort("exact", exact);
    const auto quotient = graph.createTemporaryValue(byte);
    f.op(grh::op::div, "divide", {one, q}, quotient);
    graph.bindOutputPort("quotient", quotient);

    require(run(design, "grhsim-simplify-two-state-map", {"-logic-domain=4state"}), "Mapping skipped");
    require(!graph.findOperation("counter__bval") && graph.opKind(add) == grh::op::add,
            "Known counter feedback should stay single-rail");
    require(graph.findOperation("first__bval") && graph.findOperation("second__bval"),
            "Unknown data did not propagate through state feedback");
    auto outputDef = [&](std::string_view name) {
        for (const auto& p : graph.outputPorts())
            if (p.name == name) return graph.valueDef(p.value);
        throw std::runtime_error("Missing output mask");
    };
    for (auto name : {"counter_out__bval", "exact__bval"}) {
        const auto id = outputDef(name);
        require(graph.opKind(id) == grh::op::constant && readAttribute<std::string>(graph, id, "constValue") == "'0",
                "Known output must retain a zero mask port");
    }
    require(graph.opKind(outputDef("quotient__bval")) != grh::op::constant,
            "Division by a possibly zero known integer needs a dynamic mask");
}

void checkKnownArrayMapping()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::FourState, {}};
    const LogicalType array{ValueType::Logic, 24, false, LogicDomain::FourState, {3}};
    const auto base = f.literal("base", array, "'0");
    const auto enable = f.input("enable");
    const auto index = f.input("index", {ValueType::Logic, 2, false, LogicDomain::TwoState, {}});
    const auto data = f.input("data", byte);
    const auto zero = f.literal("zero", byte, "8'h00");
    const std::array<ValueId, 1> coords{index};
    const grh::CombArrayUpdateEntry entries[]{{enable, coords, data}, {enable, coords, zero}};
    const auto result = grh::createCombArrayUpdate(graph, base, entries);
    graph.bindOutputPort("result", result);
    const auto read = graph.createTemporaryValue(byte);
    f.op(grh::op::sliceArray, "lookup", {base, index}, read);
    graph.bindOutputPort("lookup", read);
    const auto inRange = graph.createTemporaryValue(byte);
    f.op(grh::op::sliceArray, "in_range", {result, enable}, inRange);
    graph.bindOutputPort("in_range", inRange);
    require(run(design, "grhsim-simplify-two-state-map", {"-logic-domain=4state"}), "No array mapping");
    const auto shadow = graph.valueDef(graph.outputPorts()[3].value);
    for (const auto id : {graph.valueDef(result), shadow}) {
        require(graph.opKind(id) == grh::op::combArrayUpdate && grh::verifyCombArrayUpdate(graph, id).empty(),
                "Known controls must preserve compact, well-typed array updates");
        const auto args = graph.opOperands(id);
        require(args[1] == enable && args[2] == index && args[4] == enable && args[5] == index,
                "Mask updates changed control or index");
    }
    require(graph.opOperands(shadow)[3] == graph.inputPorts().back().value,
            "Mask update did not use the input mask");
    require(graph.opKind(graph.valueDef(graph.outputPorts()[4].value)) != grh::op::constant,
            "Known index 3 still produces X for a three-row array");
    for (auto v : {inRange, graph.outputPorts()[5].value})
        require(graph.opKind(graph.valueDef(v)) == grh::op::sliceArray,
                "A proven in-range index should read directly without an invalid-address mux");
}

void checkSignedStateIndexMapping()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::FourState, {}};
    const LogicalType array{ValueType::Logic, 32, false, LogicDomain::FourState, {4}};
    const auto index = f.input("index", {ValueType::Logic, 2, true, LogicDomain::TwoState, {}});
    const auto base = f.literal("base", array, "32'h04030201");
    f.reg("rows", "32'h04030201", array);
    const auto state = graph.createTemporaryValue(byte);
    const auto raw = graph.createTemporaryValue(byte);
    const auto read = f.op(grh::op::registerReadArrayPort, "row_read", {index}, state);
    graph.setAttr(read, "regSymbol", std::string("rows"));
    f.op(grh::op::sliceArray, "raw_read", {base, index}, raw);
    graph.bindOutputPort("state", state);
    graph.bindOutputPort("raw", raw);
    require(run(design, "grhsim-simplify-two-state-map", {"-logic-domain=4state"}), "Mapping skipped");
    require(!graph.findOperation("rows__bval"), "Known storage acquired a redundant mask");
    grhsim_test::Oracle oracle(graph);
    for (unsigned i = 0; i < 4; ++i) {
        const auto outputs = oracle.eval({{"index", i}}).outputs;
        const auto value = [&](const std::string& name) {
            return slang::SVInt::fromString(outputs.at(name)).as<uint64_t>();
        };
        require(value("state") == (i < 2 ? i + 1 : 255) && value("state__bval") == (i < 2 ? 0 : 255),
                "A negative state address must produce X even with known storage and address bits");
        require(value("raw") == i + 1 && value("raw__bval") == 0,
                "Raw sliceArray coordinates must retain unsigned interpretation");
    }
}

void checkUnreadInitialXPairs()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::FourState, {}};
    const auto clock = f.input("clock");
    const auto data = f.input("data", byte);
    const auto enabled = f.literal("enabled", f.bit, "1'b1");
    for (const std::string name : {"unused", "read_a", "read_b", "random", "shared", "other"}) {
        f.reg(name, "'x", byte);
        f.write("write_" + name, name, 0, {enabled, data, clock});
    }
    run(design, "grhsim-simplify-two-state-map", {"-logic-domain=4state", "-randomize-initial-x=1"});
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    // Only one half is observed. Both cells still participate at time zero.
    f.read("read_a");
    f.read("read_b__bval");
    grh::setStateInitSpec(graph, graph.findOperation("random"), {{grh::InitKind::Random}});
    graph.setAttr(graph.findOperation("other"), "grhsim.initialXMask", std::string("shared__bval"));
    auto intact = [&](const std::string& name) {
        return graph.findOperation(name) && graph.findOperation(name + "__bval");
    };
    simplify::StateOptions options;
    simplify::StateStats stats;
    options.unreadPairs = true;
    graph.addDeclaredSymbol(graph.operationSymbol(graph.findOperation("unused")));
    simplify::optimizeStateDeclarations(graph, 2, options, false, stats);
    require(intact("unused"), "Declared symbol protection lost an initialization pair");
    graph.removeDeclaredSymbol(graph.operationSymbol(graph.findOperation("unused")));
    options.keepDeclared = false;
    simplify::optimizeStateDeclarations(graph, 2, options, true, stats);
    require(intact("unused"), "Observable settling rounds lost an initialization pair");
    run(design, "grhsim-simplify-state", {"-unread=0", "-unread-pairs=1"}, 2, false);
    run(design, "grhsim-simplify-state", {}, 2, false);
    require(intact("unused"), "Removing an initialization pair requires both options");
    require(run(design, "grhsim-simplify-state", {"-unread-pairs=1"}, 2, false),
            "Unread pair did not trigger state optimization");
    require(!graph.findOperation("unused") && !graph.findOperation("unused__bval") &&
                !graph.findOperation("write_unused") &&
                graph.metadata("grhsim.simplify.state.unread-pairs") == AttributeValue(int64_t{1}) &&
                graph.metadata("grhsim.simplify.state.unread") == AttributeValue(int64_t{2}),
            "An unread initialization pair must be removed as a unit");
    for (const auto name : {"read_a", "read_b", "random", "shared", "other"})
        require(intact(name), "Observable or nonunique initialization pair lost");
    require(!run(design, "grhsim-simplify-state", {"-unread-pairs=1"}, 2, false),
            "Unread pair elimination did not converge");
    run(design, "grhsim-simplify-verify");
}

void checkGuardedReadMapping()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    auto byte = f.byte, bit = f.bit;
    byte.domain = bit.domain = LogicDomain::FourState;
    const LogicalType array{ValueType::Logic, 24, false, LogicDomain::FourState, {3}};
    const auto base = f.literal("base", array, "'0");
    const auto index = f.input("index", f.byte);
    const auto three = f.literal("extent", byte, "8'd3");
    const auto zero = f.literal("zero", byte, "8'd0");
    const auto lane = f.literal("lane", {ValueType::Logic, 32, false, LogicDomain::FourState, {}}, "32'd2");
    const auto valid = graph.createTemporaryValue(bit);
    f.op(grh::op::lt, "valid", {index, three}, valid);
    auto read = [&](const std::string& name, ValueId address, bool expose) {
        const auto raw = graph.createTemporaryValue(byte);
        f.op(grh::op::sliceArray, name, {base, address}, raw);
        if (expose) graph.bindOutputPort(name, raw);
        const auto selected = graph.createTemporaryValue(byte);
        f.op(grh::op::mux, name + "_mux", {valid, raw, zero}, selected);
        graph.bindOutputPort(name + "_result", selected);
    };
    read("fixed", lane, true);
    read("private", index, false);
    read("visible", index, true);
    read("wrong_index", three, false);
    const auto nonzero = graph.createTemporaryValue(bit);
    f.op(grh::op::reduceOr, "test", {index}, nonzero);
    const auto div = graph.createTemporaryValue(byte);
    f.op(grh::op::div, "div", {three, index}, div);
    const auto guarded = graph.createTemporaryValue(byte);
    f.op(grh::op::mux, "if_nonzero", {nonzero, div, zero}, guarded);
    graph.bindOutputPort("selected", guarded);
    require(run(design, "grhsim-simplify-two-state-map", {"-logic-domain=4state"}), "No mapping");
    auto known = [&](std::string_view name) {
        for (const auto& port : graph.outputPorts()) {
            if (port.name != name) continue;
            const auto def = graph.valueDef(port.value);
            return graph.opKind(def) == grh::op::constant &&
                   readAttribute<std::string>(graph, def, "constValue") == "'0";
        }
        throw std::runtime_error("Missing mask port");
    };
    require(known("fixed__bval") && known("private_result__bval") && known("selected__bval"),
            "A wide constant index or a proven guard introduced a dynamic mask");
    require(!known("visible__bval") && !known("wrong_index_result__bval"),
            "Guard removed X from an exposed read or an unrelated address");
}

void checkBooleanMux()
{
    Design design;
    StateFixture fixture(design);
    auto& graph = fixture.graph;
    const auto select = fixture.input("select");
    const auto data = fixture.input("data");
    const auto other = fixture.input("other");
    const auto zero = fixture.literal("zero", fixture.bit, "1'b0");
    const auto one = fixture.literal("one", fixture.bit, "1'b1");
    const auto mux = [&](std::string name, ValueId high, ValueId low, const LogicalType& type, bool direct = false) {
        const auto result = graph.createTemporaryValue(type);
        const auto operation = fixture.op(grh::op::mux, name, {select, high, low}, result);
        const auto output = direct ? result : graph.createTemporaryValue(type);
        if (!direct) fixture.op(grh::op::bitNot, name + "_invert", {result}, output);
        graph.bindOutputPort(name + "_out", output);
        return operation;
    };
    const auto andZero = mux("and_zero", data, zero, fixture.bit);
    const auto andSelf = mux("and_self", data, select, fixture.bit);
    const auto orOne = mux("or_one", one, data, fixture.bit);
    const auto orSelf = mux("or_self", select, data, fixture.bit);
    const auto ordinary = mux("ordinary", data, other, fixture.bit);
    const auto output = mux("output", data, zero, fixture.bit, true);
    const auto attributed = mux("attributed", data, zero, fixture.bit);
    graph.setAttr(attributed, "custom", true);
    const auto declared = mux("declared", one, data, fixture.bit);
    graph.addDeclaredSymbol(graph.operationSymbol(declared));
    const LogicalType fourState{ValueType::Logic, 1, false, LogicDomain::FourState, {}};
    const auto four = mux("four", fixture.input("four_data", fourState),
                          fixture.literal("four_zero", fourState, "1'b0"), fourState);
    const LogicalType signedBit{ValueType::Logic, 1, true, LogicDomain::TwoState, {}};
    const auto signedData = mux("signed_mux", fixture.input("signed_data", signedBit),
                                fixture.literal("signed_zero", signedBit, "1'b0"), signedBit);
    const auto wide = mux("wide", fixture.input("byte_data", fixture.byte),
                          fixture.literal("byte_zero", fixture.byte, "8'h00"), fixture.byte);
    require(simplify::cheapenGraph(graph, 4), "Boolean muxes should be cheaper as gates");
    for (const auto operation : {andZero, andSelf, orOne, orSelf}) {
        const auto kind = operation == andZero || operation == andSelf ? grh::op::bitAnd : grh::op::bitOr;
        require(graph.opKind(operation) == kind &&
                std::ranges::equal(graph.opOperands(operation), std::array{select, data}),
                "A Boolean gate must use the selector and the other arm");
    }
    for (const auto operation : {ordinary, output, attributed, declared, four, signedData, wide})
        require(graph.opKind(operation) == grh::op::mux, "An ineligible mux must stay intact");
    require(!simplify::cheapenGraph(graph, 1), "Boolean mux simplification must converge");
}

void checkDecoderReductions()
{
    for (const auto kind : {grh::op::reduceAnd, grh::op::reduceNand, grh::op::reduceOr, grh::op::reduceNor}) {
        Design design;
        StateFixture f(design);
        auto& g = f.graph;
        const auto input = f.input("instruction", f.byte);
        const auto inverted = g.createTemporaryValue(f.byte);
        f.op(grh::op::bitNot, "invert", {input}, inverted);
        std::vector<ValueId> bits;
        for (const int64_t bit : {7, 4, 2, 0}) {
            const auto lane = g.createTemporaryValue(f.bit);
            const auto slice = f.op(grh::op::sliceStatic, "s" + std::to_string(bit),
                                    {bit == 4 ? inverted : input}, lane);
            g.setAttr(slice, "sliceStart", bit);
            g.setAttr(slice, "sliceEnd", bit);
            bits.push_back(lane);
        }
        auto nibble = f.byte;
        nibble.width = 4;
        const auto packed = g.createTemporaryValue(nibble);
        g.replaceOperands(f.op(grh::op::concat, "bits", {}, packed), bits);
        const auto result = g.createTemporaryValue(f.bit);
        const auto reduction = f.op(kind, "match", {packed}, result);
        g.bindOutputPort("match", result);
        require(simplify::cheapenGraph(g, 2), "Expected a masked instruction comparison");
        const bool equal = kind == grh::op::reduceAnd || kind == grh::op::reduceNor;
        const bool ones = kind == grh::op::reduceAnd || kind == grh::op::reduceNand;
        const auto args = g.opOperands(reduction);
        const auto mask = g.valueDef(args.front());
        require(g.opKind(reduction) == (equal ? grh::op::eq : grh::op::ne) && args.size() == 2 &&
                g.opKind(mask) == grh::op::bitAnd && g.opOperands(mask)[0] == input &&
                readAttribute<std::string>(g, g.valueDef(g.opOperands(mask)[1]), "constValue") == "8'd149" &&
                readAttribute<std::string>(g, g.valueDef(args[1]), "constValue") == (ones ? "8'd133" : "8'd16"),
                "Masked instruction comparison lost bit positions or polarity");
        require(!simplify::cheapenGraph(g, 1), "Repacking reductions must converge");
    }
    enum class Case { TwoSources, FourState, Custom, Conflict };
    for (const auto test : {Case::TwoSources, Case::FourState, Case::Custom, Case::Conflict}) {
        Design design;
        StateFixture f(design);
        auto& g = f.graph;
        auto bit = f.bit, byte = f.byte, word = f.byte;
        word.width = 64;
        word.isSigned = true;
        if (test == Case::FourState) bit.domain = byte.domain = word.domain = LogicDomain::FourState;
        const auto a = f.input("a", word), b = f.input("b", word);
        std::vector<ValueId> bits;
        for (int64_t i = 0; i < 8; ++i) {
            auto lane = g.createTemporaryValue(bit);
            const auto slice = f.op(grh::op::sliceStatic, "bit" + std::to_string(i), {i < 4 ? a : b}, lane);
            const int64_t offset = (test == Case::Conflict && i == 1) ? 63 : 63 - i;
            g.setAttr(slice, "sliceStart", offset);
            g.setAttr(slice, "sliceEnd", offset);
            if (i == 1 && test == Case::Conflict) {
                const auto inverted = g.createTemporaryValue(bit);
                f.op(grh::op::bitNot, "invert", {lane}, inverted);
                lane = inverted;
            }
            bits.push_back(lane);
        }
        const auto packed = g.createTemporaryValue(byte);
        g.replaceOperands(f.op(grh::op::concat, "bits", {}, packed), bits);
        const auto result = g.createTemporaryValue(bit);
        const auto reduction = f.op(grh::op::reduceNand, "match", {packed}, result);
        if (test == Case::Custom) g.setAttr(reduction, "custom", true);
        g.bindOutputPort("match", result);
        g.bindOutputPort("tap", packed);
        simplify::cheapenGraph(g, 2);
        if (test != Case::TwoSources) {
            require(g.opKind(reduction) == grh::op::reduceNand, "Unsafe decoder rewrite");
            continue;
        }
        require(g.opKind(reduction) == grh::op::bitOr && g.valueDef(packed), "Lost shared decoder lanes");
        for (const auto arg : g.opOperands(reduction))
            require(g.opKind(g.valueDef(arg)) == grh::op::ne, "Expected two independent mismatch tests");
        const auto first = g.valueDef(g.opOperands(reduction).front());
        require(readAttribute<std::string>(g, g.valueDef(g.opOperands(first)[1]), "constValue") ==
                    "64'd17293822569102704640", "Lost the top bit of a signed decoder input");
    }
}

void checkPackedMaskedWords()
{
    enum class Case { Full, ShareSlice, ShareTerm, Declared, Port, Order, Control, Data, Custom, Signed, Four };
    for (const auto test : {Case::Full, Case::ShareSlice, Case::ShareTerm, Case::Declared, Case::Port,
                            Case::Order, Case::Control, Case::Data, Case::Custom, Case::Signed, Case::Four}) {
        Design design;
        StateFixture f(design);
        auto& g = f.graph;
        auto bit = f.bit, word = f.byte;
        if (test == Case::Signed) word.isSigned = true;
        if (test == Case::Four) bit.domain = word.domain = LogicDomain::FourState;
        const auto a = f.input("a", word), b = f.input("b", word);
        const auto e = f.input("e", bit), h = f.input("h", bit);
        unsigned next = 0;
        const auto make = [&](OperationKind kind, std::initializer_list<ValueId> args) {
            const auto op = g.createOperation(kind, g.internSymbol("node_" + std::to_string(next++)));
            const auto value = g.createTemporaryValue(bit);
            g.replaceOperands(op, {args.begin(), args.size()});
            g.addResult(op, value);
            return value;
        };
        std::vector<ValueId> lanes;
        for (int64_t i = 7; i >= 0; --i) {
            const auto slice = [&](ValueId data, int64_t offset) {
                const auto v = make(grh::op::sliceStatic, {data});
                g.setAttr(g.valueDef(v), "sliceStart", offset);
                g.setAttr(g.valueDef(v), "sliceEnd", offset);
                return v;
            };
            const auto s = slice(test == Case::Data && i == 3 ? b : a, test == Case::Order && i == 2 ? 1 : i);
            const auto x = make(grh::op::bitAnd, {test == Case::Control && i == 1 ? h : e, s});
            const auto y = make(grh::op::bitAnd, {slice(b, i), h});
            if (i == 5) {
                if (test == Case::ShareSlice) g.bindOutputPort("tap", s);
                if (test == Case::ShareTerm) g.bindOutputPort("tap", make(grh::op::bitNot, {x}));
                if (test == Case::Port) g.bindOutputPort("tap", x);
                if (test == Case::Declared) g.addDeclaredSymbol(g.operationSymbol(g.valueDef(x)));
                if (test == Case::Custom) g.setAttr(g.valueDef(x), "custom", true);
            }
            lanes.push_back(make(grh::op::bitOr, {x, y}));
        }
        const auto result = g.createTemporaryValue(word);
        const auto concat = f.op(grh::op::concat, "join", {}, result);
        g.replaceOperands(concat, lanes);
        const auto out = g.createTemporaryValue(word);
        f.op(grh::op::bitNot, "invert", {result}, out);
        g.bindOutputPort("out", out);
        const bool pack = test == Case::Full || test == Case::ShareSlice;
        require(simplify::cheapenGraph(g, 2) == pack, "Wrong masked word selection");
        if (!pack) {
            require(g.opKind(concat) == grh::op::concat && std::ranges::equal(g.opOperands(concat), lanes),
                    "A rejected masked word must be unchanged");
            continue;
        }
        require(g.opKind(concat) == grh::op::bitOr, "A multi-hot selection needs both terms");
        for (std::size_t j = 0; j != 2; ++j) {
            const auto mask = g.valueDef(g.opOperands(concat)[j]);
            const auto args = g.opOperands(mask);
            require(g.opKind(mask) == grh::op::mux && args[0] == (j ? h : e) && args[1] == (j ? b : a) &&
                    readAttribute<std::string>(g, g.valueDef(args[2]), "constValue") == "8'h0",
                    "Packed mask must select the exact input or a full-width zero");
        }
        require(g.operations().size() == (test == Case::ShareSlice ? 6 : 5), "Unexpected scalar remnants");
        require(!simplify::cheapenGraph(g, 1), "Masked word packing must converge");
    }
}

void checkShiftNetworks()
{
    enum class Case { Left, RightFill, Tap, WrongLane, DifferentPad, SwapDirection, DuplicateBit,
                      Intermediate, Public, ChangedDistance, ReversedBase, AttributedSelect,
                      FourStateIndex, SignedIndex, ArrayOutput };
    for (const auto test : {Case::Left, Case::RightFill, Case::Tap, Case::WrongLane, Case::DifferentPad,
                            Case::SwapDirection, Case::DuplicateBit, Case::Intermediate, Case::Public,
                            Case::ChangedDistance, Case::ReversedBase, Case::AttributedSelect,
                            Case::FourStateIndex, Case::SignedIndex, Case::ArrayOutput}) {
        Design design;
        StateFixture f(design);
        auto& g = f.graph;
        const auto type = [](int32_t w) { return LogicalType{ValueType::Logic, w, false, LogicDomain::TwoState, {}}; };
        const auto make = [&](OperationKind kind, std::initializer_list<ValueId> operands, int32_t width = 1) {
            const auto operation = g.createTemporaryOperation(kind);
            g.replaceOperands(operation, {operands.begin(), operands.size()});
            const auto v = g.createTemporaryValue(type(width));
            g.addResult(operation, v);
            return v;
        };
        const auto bit = [&](ValueId value, int64_t i) {
            const auto v = make(grh::op::sliceStatic, {value});
            g.setAttr(g.valueDef(v), "sliceStart", i);
            g.setAttr(g.valueDef(v), "sliceEnd", i);
            return v;
        };
        constexpr int width = 9;
        const auto data = f.input("data", type(width)), amount = f.input("amount", type(4));
        const auto other = f.input("other", type(4)), fill = f.input("fill");
        const auto zero = f.literal("zero", f.bit, "1'b0");
        std::vector<ValueId> rows;
        for (int i = 0; i < width; ++i)
            rows.push_back(bit(data, test == Case::ReversedBase ? width - 1 - i : i));
        for (int k : {3, 2, 1, 0}) {
            const int count = 1 << k;
            const bool left = test != Case::RightFill && !(test == Case::SwapDirection && k == 1);
            const auto sel = bit((test == Case::ChangedDistance && k == 0) ? other : amount,
                                 test == Case::DuplicateBit && k == 0 ? 1 : k);
            if (test == Case::AttributedSelect && k == 1) g.setAttr(g.valueDef(sel), "custom", true);
            const auto start = rows.size() - width;
            ValueId mask;
            if (test == Case::RightFill && count > 1) {
                const auto ones = f.literal("ones" + std::to_string(k), type(count),
                                            std::to_string(count) + "'b" + std::string(count, '1'));
                const auto zeros = f.literal("zeros" + std::to_string(k), type(count),
                                             std::to_string(count) + "'b0");
                mask = make(grh::op::mux, {fill, ones, zeros}, count);
            }
            for (int j = 0; j < width; ++j) {
                const int src = left ? j - count : j + count;
                auto t = src >= 0 && src < width ? rows[start + src] : zero;
                if (test == Case::RightFill && src >= width)
                    t = count == 1 ? fill : bit(mask, src - width);
                if (test == Case::DifferentPad && j == 0 && k == 0) t = fill;
                if (test == Case::WrongLane && j == 6 && k == 1) t = rows[start + 3];
                rows.push_back(make(grh::op::mux, {sel, t, rows[start + j]}));
            }
        }
        if (test == Case::Tap) g.bindOutputPort("tap", rows[width]);
        std::ranges::reverse(rows);
        const auto packed = make(grh::op::concat, {}, width * 5);
        g.setValueLogicalType(packed, {ValueType::Logic, width * 5, false, LogicDomain::TwoState, {5}});
        g.replaceOperands(g.valueDef(packed), rows);
        if (test == Case::ArrayOutput) g.bindOutputPort("array_tap", packed);
        auto indexType = type(test == Case::SignedIndex ? 4 : 3);
        if (test == Case::SignedIndex) indexType.isSigned = true;
        if (test == Case::FourStateIndex) indexType.domain = LogicDomain::FourState;
        const auto index = f.literal("index", indexType, test == Case::Intermediate ? "3'd3" :
                                     test == Case::SignedIndex ? "4'sd4" : "3'd4");
        const auto last = make(grh::op::sliceArray, {packed, index}, width);
        g.bindOutputPort("result", test == Case::Public ? last : make(grh::op::bitNot, {last}, width));
        simplify::cheapenGraph(g, 1);
        const auto actual = g.opKind(g.valueDef(last));
        const auto expected = test == Case::Left ? grh::op::shl :
                              test == Case::RightFill ? grh::op::bitXor : grh::op::sliceArray;
        require(actual == expected, "Wrong selection of a packed shift network");
        if (test == Case::Left || test == Case::RightFill)
            require(!simplify::cheapenGraph(g, 2), "Packed shifts must converge");
    }
}

void checkDeclaredStateLiveness()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const auto clock = f.input("clock");
    const auto data = f.input("data", f.byte);
    f.reg("probe");
    f.write("update", "probe", 0, {f.input("enable"), data, clock});
    const auto debug = graph.createValue(graph.internSymbol("debug"), f.byte);
    f.op(grh::op::bitNot, "debug_driver", {f.read("probe", {}, false)}, debug);
    graph.addDeclaredSymbol(graph.valueSymbol(debug));
    graph.bindOutputPort("out", data);
    const auto external = graph.createValue(graph.internSymbol("external"), f.byte);
    f.op(grh::op::bitNot, "external_driver", {data}, external);
    graph.setMetadata("firrtl.externalInstanceOutputPorts", std::vector<std::string>{"external"});

    auto& child = design.createGraph("child");
    const auto pin = child.createValue(child.internSymbol("pin"), f.byte);
    const auto pout = child.createValue(child.internSymbol("pout"), f.byte);
    child.bindInputPort("pin", pin);
    child.bindOutputPort("pout", pout);
    const auto invert = child.createOperation(grh::op::bitNot, child.internSymbol("invert"));
    child.addOperand(invert, pin);
    child.addResult(invert, pout);
    const auto unused = graph.createValue(graph.internSymbol("unused"), f.byte);
    const auto instance = f.op(grh::op::instance, "inst", {data}, unused);
    graph.setAttr(instance, "moduleName", std::string("child"));
    graph.setAttr(instance, "instanceName", std::string("u"));
    run(design, "hier-flatten", {"-sym-protect=stateful"});
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    const auto checkpoint = StoreJson{}.storeToString(design);
    require(bool(checkpoint), "Cannot store declaration checkpoint");
    auto restored = LoadJson{}.load(*checkpoint);
    for (auto* model : {&design, &restored}) {
        run(*model, "grhsim-simplify-fold");
        run(*model, "grhsim-simplify-state");
        const auto& top = *model->findGraph("dut");
        require(top.findValue("debug") && top.findOperation("probe") && !top.findValue("unused"),
                "Default protection must retain the declared probe alone");
        for (const auto name : {"grhsim-simplify-fold", "grhsim-simplify-state", "grhsim-simplify-verify"})
            run(*model, name, {}, 2, false);
        require(!top.findValue("debug") && !top.findOperation("probe") && !top.findOperation("update") &&
                top.findValue("external") && top.inputPortValue("data") && top.outputPortValue("out") &&
                top.validateDeclaredSymbols().empty(), "Dropping debug roots damaged an observable port or kept dead state");
    }
}

void checkSharedReadPorts(int width, bool dynamic)
{
    Design design;
    StateFixture fixture(design);
    auto& graph = fixture.graph;
    const auto index = dynamic ? fixture.input("index") : fixture.literal("index", fixture.bit, "1'b1");
    const auto leaf = LogicalType{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
    fixture.reg("bank", "'0", {ValueType::Logic, width * 2, false, LogicDomain::TwoState, {2}});
    const auto makeRead = [&](std::string_view name) {
        const auto result = graph.createTemporaryValue(leaf);
        const auto read = fixture.op(grh::op::registerReadArrayPort, name, {index}, result);
        graph.setAttr(read, "regSymbol", std::string("bank"));
        return result;
    };
    const auto forUpdate = makeRead("read_for_update");
    const auto forSnapshot = makeRead("read_for_snapshot");
    const auto a = graph.createTemporaryValue(leaf);
    const auto b = graph.createTemporaryValue(leaf);
    const auto first = fixture.op(grh::op::bitNot, "invert_update", {forUpdate}, a);
    fixture.op(grh::op::bitNot, "invert_snapshot", {forSnapshot}, b);
    const auto out = graph.createTemporaryValue(leaf);
    const auto consumer = fixture.op(grh::op::bitXor, "consumer", {a, b}, out);
    graph.bindOutputPort("out", out);
    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-share"})
        run(design, pass);
    const auto operands = graph.opOperands(consumer);
    require(graph.opOperands(first).front() == forUpdate && operands[0] == a && operands[1] == a,
            "Equivalent indexed reads and their downstream pure expressions must share representatives");
}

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
    const auto off = fixture.literal("disabled", fixture.bit, "1'b0");
    fixture.write("disabled_write", "interleaved", 3, {off, a, mask, reset}, grh::op::registerWriteMaskPort);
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

    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"})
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

void makeNestedHolds(Design& design, bool optimize)
{
    StateFixture f(design);
    auto& graph = f.graph;
    const auto clock = f.input("clock"), write = f.input("write"), stall = f.input("stall");
    const auto reset = f.input("reset"), clean = f.input("clean"), enable = f.input("enable");
    const auto next = f.input("next", f.byte), zero = f.literal("zero", f.byte, "8'h00");
    const auto mask = f.literal("mask", f.byte, "8'h3c");
    const auto mux = [&](ValueId sel, ValueId yes, ValueId no) {
        const auto result = graph.createTemporaryValue(f.byte);
        f.op(grh::op::mux, "choose" + std::to_string(result.index), {sel, yes, no}, result);
        return result;
    };
    for (const auto name : {"normal", "inverse", "both", "hold", "competing", "masked", "other"})
        f.reg(name, "8'h59");
    const auto normal = f.read("normal"), both = f.read("both"), hold = f.read("hold");
    const auto chain = [&](ValueId q) {
        return mux(reset, zero, mux(clean, zero, mux(enable, next, q)));
    };
    const auto shared = chain(normal);
    graph.bindOutputPort("observed", shared);
    f.write("update", "normal", 0, {write, shared, clock});
    f.write("inverted", "inverse", 0, {write, mux(stall, f.read("inverse"), next), clock});
    f.write("branches", "both", 0, {write, mux(reset, mux(stall, both, zero), mux(enable, next, both)), clock});
    f.write("inactive", "hold", 0, {write, mux(stall, mux(enable, hold, hold), hold), clock});
    f.write("first", "competing", 0, {enable, next, clock});
    f.write("second", "competing", 1, {write, chain(f.read("competing")), clock});
    f.write("partial", "masked", 0, {write, chain(f.read("masked")), mask, clock}, grh::op::registerWriteMaskPort);
    f.read("other");
    f.write("foreign", "other", 0, {write, shared, clock});
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    if (!optimize) return;
    run(design, "grhsim-simplify-state", {"-coalesce=0", "-duplicate=0", "-invariant=0", "-identity=0"});
    const auto args = [&](std::string_view name) { return graph.opOperands(graph.findOperation(name)); };
    require(args("update")[1] != write && args("update")[2] != shared && args("inverted")[2] == next &&
            args("branches")[1] != write && args("foreign")[2] == shared && args("second")[1] == write &&
            args("partial")[1] == write && graph.outputPortValue("observed") == shared &&
            graph.opKind(graph.valueDef(args("inactive")[2])) == grh::op::constant,
            "Nested self-hold extraction missed a guard or changed a shared, masked or ordered write");
    run(design, "grhsim-simplify-fold");
    run(design, "grhsim-simplify-verify");
}

void checkNestedHolds()
{
    Design reference, design;
    makeNestedHolds(reference, false);
    makeNestedHolds(design, true);
    auto& graph = *design.findGraph("dut");
    auto& original = *reference.findGraph("dut");
    auto before = makeSchedule(original), after = makeSchedule(graph);
    grhsim_test::ScheduleInterpreter a(reference, original, before, {}), b(design, graph, after, {});
    for (unsigned bits = 0; bits < 32; ++bits) {
        for (auto data : {0, 255, 93}) {
            for (unsigned clk : {0, 1}) {
                const std::map<std::string, uint64_t> values{
                    {"clock", clk}, {"write", bits & 1}, {"stall", (bits >> 1) & 1},
                    {"reset", (bits >> 2) & 1}, {"clean", (bits >> 3) & 1},
                    {"enable", bits >> 4}, {"next", static_cast<uint64_t>(data)}};
                require(a.eval(values).outputs == b.eval(values).outputs, "Nested hold changed a clocked output");
            }
        }
    }
}

void checkStateOptimizations()
{
    Design baseline;
    makeStateGraph(baseline);
    const auto count = [](const Graph& graph, std::string_view feature) {
        return std::get<int64_t>(graph.metadata("grhsim.simplify.state." + std::string(feature)).value_or(int64_t{0}));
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
    require(!graph.findOperation("disabled_write"), "Constant-false masked write survived");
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
                count(graph, "before.writes") > count(graph, "after.writes"),
            "State pass did not record the graph counts before and after rewriting");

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

void checkStatePipelines()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const auto clock = f.input("clock");
    const auto enable = f.input("enable");
    const auto input = f.input("data", f.byte);
    auto constant = f.literal("zero", f.byte, "8'h0");
    auto dead = input, left = input, right = input;
    for (unsigned i = 0; i < 5; ++i) {
        const auto stage = [&](std::string prefix, ValueId data, bool output) {
            const auto name = prefix + std::to_string(i);
            f.reg(name);
            f.write(name + "_write", name, 0, {enable, data, clock});
            return f.read(name, {}, output);
        };
        const auto inverted = graph.createTemporaryValue(f.byte);
        f.op(grh::op::bitNot, "invert" + std::to_string(i), {dead}, inverted);
        dead = stage("dead", inverted, false);
        constant = stage("constant", constant, i == 4);
        left = stage("left", left, i == 4);
        right = stage("right", right, i == 4);
    }
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    const auto deadName = graph.valueDisplayName(graph.opResults(graph.findOperation("invert2")).front());
    const std::vector<std::string> keep{"data", "source"};
    for (const auto key : {simplify::valueSourcesMetadata, std::string_view("f54.value-activities")})
        graph.setMetadata(key, std::vector<std::string>{deadName, "dead", "data", "source"});
    const auto before = StoreJson{}.storeToString(design);
    require(before && !run(design, "grhsim-simplify-state", {"-coalesce=0", "-self-hold=0", "-identity=0",
                "-invariant=0", "-unread=0", "-duplicate=0", "-groups=0", "-split-arrays=0"}) &&
                before == StoreJson{}.storeToString(design), "Disabled state pass edited the pipeline");
    require(run(design, "grhsim-simplify-state"), "State pipelines were not optimized");
    run(design, "grhsim-simplify-verify");
    for (const auto key : {simplify::valueSourcesMetadata, std::string_view("f54.value-activities")})
        require(graph.metadata(key) == AttributeValue(keep), "Dead operand annotations survived");
    for (const auto key : {"after.states", "after.writes", "invariant", "duplicate", "unread"})
        require(graph.metadata("grhsim.simplify.state." + std::string(key)) == AttributeValue(int64_t{5}),
                "Unexpected state pipeline count for " + std::string(key));
    require(!graph.findOperation("invert0") && !graph.findOperation("dead0_read") &&
            graph.opKind(graph.valueDef(graph.outputPortValue("constant4"))) == grh::op::constant &&
            !run(design, "grhsim-simplify-state"), "One pass did not converge on the pipeline");
}

void checkArrayViewFolding()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const LogicalType pair{ValueType::Logic, 16, false, LogicDomain::TwoState, {2}};
    const LogicalType single{ValueType::Logic, 8, false, LogicDomain::TwoState, {1}};
    const auto packed = f.input("packed", {ValueType::Logic, 16, false, LogicDomain::TwoState, {}});
    const auto select = f.input("select");
    const auto byte = f.input("byte", f.byte);
    const auto zero = f.literal("zero", f.bit, "1'b0");
    const auto one = f.literal("one", f.bit, "1'b1");
    const auto view = graph.createTemporaryValue(pair);
    f.op(grh::op::assign, "view", {packed}, view);
    const auto high = graph.createTemporaryValue(f.byte);
    const auto slice = f.op(grh::op::sliceArray, "high", {view, one}, high);
    graph.bindOutputPort("high", high);
    const auto left = graph.createTemporaryValue(single);
    f.op(grh::op::assign, "left", {byte}, left);
    const auto right = graph.createTemporaryValue(single);
    f.op(grh::op::assign, "right", {high}, right);
    const auto choice = graph.createTemporaryValue(single);
    f.op(grh::op::mux, "choose", {select, left, right}, choice);
    const auto result = graph.createTemporaryValue(f.byte);
    const auto leaf = f.op(grh::op::sliceArray, "leaf", {choice, zero}, result);
    graph.bindOutputPort("result", result);
    const auto item = graph.createTemporaryValue(single);
    f.op(grh::op::arrayCreate, "item", {byte}, item);
    const auto gated = graph.createTemporaryValue(single);
    f.op(grh::op::mux, "gated", {select, f.literal("empty", single, "8'h00"), item}, gated);
    const auto gatedResult = graph.createTemporaryValue(f.byte);
    const auto gatedLeaf = f.op(grh::op::sliceArray, "gated_leaf", {gated, zero}, gatedResult);
    graph.bindOutputPort("gated_result", gatedResult);
    const auto assembled = graph.createTemporaryValue(pair);
    f.op(grh::op::arrayCreate, "assembled", {byte, high}, assembled);
    const auto selected = graph.createTemporaryValue(pair);
    f.op(grh::op::mux, "array_mux", {select, assembled, f.literal("constant", pair, "16'ha51b")}, selected);
    const auto output = graph.createTemporaryValue(f.byte);
    const auto projected = f.op(grh::op::sliceArray, "project", {selected, one}, output);
    graph.bindOutputPort("output", output);
    require(simplify::cheapenGraph(graph, 2), "Expected scalar projections");
    require(graph.opKind(slice) == grh::op::sliceStatic && graph.opOperands(slice).front() == packed &&
            readAttribute<int64_t>(graph, slice, "sliceStart") == 8, "Did not slice through the port view");
    require(graph.opKind(leaf) == grh::op::mux && graph.opOperands(leaf)[0] == select &&
            graph.opOperands(leaf)[1] == byte && graph.opOperands(leaf)[2] == high &&
            !graph.opAttrRange(leaf).find(simplify::readConstantIndicesAttr), "Invalid singleton mux projection");
    require(graph.opKind(gatedLeaf) == grh::op::mux && graph.opOperands(gatedLeaf)[2] == byte &&
            graph.opKind(graph.valueDef(graph.opOperands(gatedLeaf)[1])) == grh::op::constant,
            "Array constructor and literal did not form a scalar mux");
    require(graph.opKind(projected) == grh::op::mux && graph.opOperands(projected)[1] == high &&
            readAttribute<std::string>(graph, graph.valueDef(graph.opOperands(projected)[2]), "constValue") == "8'ha5",
            "Array mux projected the wrong constant or field");
}

void checkSingleLeafAssignFolding()
{
    {
        Design design;
        StateFixture f(design);
        auto& graph = f.graph;
        const LogicalType single{ValueType::Logic, 8, false, LogicDomain::TwoState, {1}};
        const auto source = f.input("source", f.byte);
        const auto wrapper = graph.createTemporaryValue(single);
        f.op(grh::op::assign, "wrapper", {source}, wrapper);
        const auto copied = graph.createTemporaryValue(f.byte);
        f.op(grh::op::assign, "assign_projection", {wrapper}, copied);
        const auto zero = f.literal("zero", f.bit, "1'b0");
        const auto indexed = graph.createTemporaryValue(f.byte);
        f.op(grh::op::sliceArray, "array_projection", {wrapper, zero}, indexed);
        const auto output = graph.createTemporaryValue(f.byte);
        const auto combine = f.op(grh::op::bitXor, "combine", {copied, indexed}, output);
        graph.bindOutputPort("out", output);

        require(simplify::cheapenGraph(graph, 2), "Expected all scalar users of a singleton wrapper to fold");
        require(!graph.findOperation("wrapper") && graph.opOperands(combine)[0] == source &&
                graph.opOperands(combine)[1] == source,
                "All scalar projections must fold together and retire their singleton wrapper");
    }
    {
        Design design;
        StateFixture f(design);
        auto& graph = f.graph;
        const LogicalType single{ValueType::Logic, 8, false, LogicDomain::TwoState, {1}};
        const auto source = f.input("source", f.byte);
        const auto wrapper = graph.createTemporaryValue(single);
        const auto wrapperOp = f.op(grh::op::assign, "wrapper", {source}, wrapper);
        const auto copied = graph.createTemporaryValue(f.byte);
        const auto projection = f.op(grh::op::assign, "projection", {wrapper}, copied);
        const auto arrayCopy = graph.createTemporaryValue(single);
        f.op(grh::op::assign, "array_consumer", {wrapper}, arrayCopy);
        graph.bindOutputPort("out", arrayCopy);

        simplify::cheapenGraph(graph, 2);
        require(graph.findOperation("wrapper") == wrapperOp &&
                graph.opKind(projection) == grh::op::assign && graph.opOperands(projection).front() == wrapper,
                "A non-projection array consumer must keep the shared wrapper intact");
    }
}

void checkUnresolvedArrayArms()
{
    for (bool reverse : {false, true}) {
        Design design;
        StateFixture f(design);
        auto& graph = f.graph;
        const LogicalType pair{ValueType::Logic, 16, false, LogicDomain::TwoState, {2}};
        const auto shared = f.input("shared", pair);
        const auto index = f.literal("index", f.bit, "1'b1");
        const auto assembled = graph.createTemporaryValue(pair);
        f.op(grh::op::arrayCreate, "assemble", {f.input("lo", f.byte), f.input("hi", f.byte)}, assembled);
        const auto selected = graph.createTemporaryValue(pair);
        const auto mux = f.op(grh::op::mux, "choose",
                              {f.input("select"), reverse ? shared : assembled, reverse ? assembled : shared}, selected);
        const auto out = graph.createTemporaryValue(f.byte);
        const auto slice = f.op(grh::op::sliceArray, "slice", {selected, index}, out);
        graph.bindOutputPort("out", out);
        const auto other = graph.createTemporaryValue(f.byte);
        f.op(grh::op::sliceArray, "other", {shared, index}, other);
        graph.bindOutputPort("also", other);
        simplify::cheapenGraph(graph, 2);
        require(graph.opKind(slice) == grh::op::sliceArray && graph.opOperands(slice).front() == selected &&
                graph.valueDef(selected) == mux && graph.opOperands(mux)[reverse ? 1 : 2] == shared,
                "A partially resolved mux exposed a new array projection");
    }
}

void checkSingletonUpdatePriority()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const LogicalType single{ValueType::Logic, 8, false, LogicDomain::TwoState, {1}};
    const auto clock = f.input("clock");
    const auto enabled = f.input("enabled");
    const auto reset = graph.createTemporaryValue(f.bit);
    f.op(grh::op::bitNot, "invert", {enabled}, reset);
    const auto zero = f.literal("zero", f.bit, "1'h0");
    const auto resetData = f.literal("reset_data", single, "8'h00");
    f.reg("table", "8'h00", single);
    const auto old = graph.createTemporaryValue(single);
    graph.setAttr(f.op(grh::op::registerReadPort, "read", {}, old), "regSymbol", std::string("table"));
    graph.bindOutputPort("out", old);
    const std::array index{zero};
    const std::array patches{
        grh::CombArrayUpdateEntry{f.input("first"), index, f.input("x", f.byte)},
        grh::CombArrayUpdateEntry{f.input("last"), index, f.input("y", f.byte)}
    };
    const auto next = grh::createCombArrayUpdate(graph, old, patches);
    f.write("update", "table", 0, {enabled, next, clock});
    f.write("reset", "table", 1, {reset, resetData, clock});
    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"}) run(design, pass);
    simplify::StateStats stats;
    require(simplify::splitStateArrays(graph, {}, stats) && stats.splitArrays == 1, "Expected one scalar table");
    simplify::optimizeStateWrites(graph, 2, {}, false, stats);
    std::size_t writers = 0;
    for (const auto op : graph.operations()) {
        require(graph.opKind(op) != grh::op::combArrayUpdate, "Unnecessary single-leaf update");
        if (graph.opKind(op) != sim::op::registerWritePort) continue;
        ++writers;
        const auto operands = graph.opOperands(op);
        if (operands[1] == reset) continue;
        require(operands[1] == enabled, "Lost multi-writer guard");
        auto value = operands[2];
        for (const auto& patch : patches | std::views::reverse) {
            const auto mux = graph.valueDef(value);
            require(graph.opKind(mux) == grh::op::mux && graph.opOperands(mux)[0] == patch.enable &&
                    graph.opOperands(mux)[1] == patch.data, "Single-leaf update priority changed");
            value = graph.opOperands(mux)[2];
        }
    }
    require(writers == 2 && !stats.coalesce, "Singleton writers were coalesced");
}

void checkArrayFeedback()
{
    const auto build = [](Design& design) {
        StateFixture f(design);
        auto& graph = f.graph;
        const auto clk = f.input("clk");
        const auto en = f.input("en");
        const auto sel = f.input("sel");
        const auto d = f.input("d", f.byte);
        const auto zero = f.literal("zero", f.bit, "1'b0");
        const auto whole = [&](const std::string& name, LogicalType type) {
            f.reg(name, type.width == 8 ? "8'h00" : "16'h0000", type);
            const auto value = graph.createTemporaryValue(type);
            graph.setAttr(f.op(grh::op::registerReadPort, name + "_read", {}, value), "regSymbol", name);
            return value;
        };
        for (const auto rank : {1, 2}) {
            const LogicalType type{ValueType::Logic, 8, false, LogicDomain::TwoState, std::vector<int64_t>(rank, 1)};
            const auto a = "a" + std::to_string(rank);
            const auto b = "b" + std::to_string(rank);
            const auto prior = whole(b, type);
            const auto read = whole(a, type);
            const auto data = graph.createTemporaryValue(type);
            f.op(grh::op::assign, a + "_view", {d}, data);
            const auto choice = graph.createTemporaryValue(type);
            f.op(grh::op::mux, b + "_choice", {sel, read, data}, choice);
            f.write(a + "_write", a, 0, {en, data, clk});
            f.write(b + "_write", b, 0, {en, choice, clk});
            graph.bindOutputPort(a, read);
            graph.bindOutputPort(b, prior);
            graph.bindOutputPort(b + "_next", choice);
        }
        const LogicalType single{ValueType::Logic, 8, false, LogicDomain::TwoState, {1}};
        const auto always = f.literal("always", f.bit, "1'h1");
        const auto patch = f.literal("patch", f.byte, "8'h5a");
        for (const std::string name : {"static_update", "dynamic_update"}) {
            const auto read = whole(name, single);
            const std::array firstIndex{zero};
            const std::array lastIndex{name == "static_update" ? zero : sel};
            const std::array updates{grh::CombArrayUpdateEntry{en, firstIndex, d},
                                     grh::CombArrayUpdateEntry{sel, lastIndex, patch}};
            const auto next = grh::createCombArrayUpdate(graph, read, updates);
            f.write(name + "_write", name, 0, {always, next, clk});
            graph.bindOutputPort(name, read);
        }
        const LogicalType type{ValueType::Logic, 16, false, LogicDomain::TwoState, {2}};
        const auto pair = f.literal("pair", type, "16'ha51b");
        for (const std::string name : {"closed", "escape", "deep"}) {
            const auto read = whole(name, type);
            auto value = graph.createTemporaryValue(type);
            f.op(grh::op::assign, name + "_view", {read}, value);
            for (int i = 0; i < (name == "deep" ? 5 : 4); ++i) {
                const auto next = graph.createTemporaryValue(type);
                f.op(grh::op::mux, name + std::to_string(i), {sel, pair, value}, next);
                value = next;
            }
            f.write(name + "_write", name, 0, {en, value, clk});
            const auto leaf = graph.createTemporaryValue(f.byte);
            f.op(grh::op::sliceArray, name + "_slice", {name == "escape" ? value : read, zero}, leaf);
            graph.bindOutputPort(name, leaf);
        }
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"}) run(design, pass);
    };
    Design before, after;
    build(before);
    build(after);
    auto& baseline = *before.findGraph("dut");
    auto& graph = *after.findGraph("dut");
    simplify::StateStats stats;
    require(simplify::splitStateArrays(graph, {}, stats) && stats.splitArrays == 7 && stats.splitArrayLeaves == 8,
            "Only the singletons and the closed four-mux feedback should split");
    for (const auto name : {"a1", "b1", "a2", "b2", "static_update", "dynamic_update", "closed"})
        require(!graph.findOperation(name) && graph.findOperation(std::string(name) + "$0"), "Missing scalar state");
    require(std::ranges::count_if(graph.operations(), [&](OperationId op) {
        return graph.opKind(op) == grh::op::combArrayUpdate;
    }) == 1, "Only the variable-index update should remain");
    require(graph.findOperation("escape") && graph.findOperation("deep") && !graph.findOperation("closed3"),
            "Feedback escaped or the mux bound was ignored");
    for (const auto pass : {"grhsim-simplify-cheapen", "grhsim-simplify-fold", "grhsim-simplify-verify"}) run(after, pass);
    const auto original = makeSchedule(baseline);
    const auto optimized = makeSchedule(graph);
    grhsim_test::ScheduleInterpreter reference(before, baseline, original, {});
    grhsim_test::ScheduleInterpreter candidate(after, graph, optimized, {});
    for (uint64_t cycle = 0; cycle < 32; ++cycle) {
        for (uint64_t level : {0, 1}) {
            const std::map<std::string, uint64_t> inputs{{"clk", level}, {"en", cycle % 3 != 0},
                                                        {"sel", cycle % 2}, {"d", (17 * cycle + 3) & 255}};
            require(reference.eval(inputs).outputs == candidate.eval(inputs).outputs, "Array feedback mismatch");
        }
    }
}

void checkArrayStateSplit()
{
    Design design;
    StateFixture fixture(design);
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock");
    const auto enable = fixture.literal("enable", fixture.bit, "1'h1");
    const auto laneEnable = fixture.input("lane_enable");
    const auto index0 = fixture.literal("index0", fixture.bit, "1'h0");
    const auto index1 = fixture.literal("index1", fixture.bit, "1'h1");
    const LogicalType bankType{ValueType::Logic, 16, false, LogicDomain::TwoState, {2}};
    const LogicalType packed16{ValueType::Logic, 16, false, LogicDomain::TwoState, {}};
    fixture.reg("bank", "16'hA1B2", bankType);
    const auto initialWrite = fixture.literal("reset_data", packed16, "16'hC3D4");
    fixture.write("bank_reset", "bank", 0, {enable, initialWrite, clock});
    const auto selectedData = fixture.literal("selected_data", fixture.byte, "8'h7D");
    fixture.write("bank_lane_write", "bank", 1, {laneEnable, index1, selectedData, clock},
                  grh::op::registerWriteArrayPort);

    const auto makeReader = [&](std::string_view name, ValueId index) {
        const auto result = graph.createTemporaryValue(fixture.byte);
        const auto operation = fixture.op(grh::op::registerReadArrayPort, name, {index}, result);
        graph.setAttr(operation, "regSymbol", std::string("bank"));
        return operation;
    };
    const auto read0 = makeReader("bank_read0", index0);
    const auto read1 = makeReader("bank_read1", index1);
    const auto indexedReads = graph.createTemporaryValue(fixture.byte);
    fixture.op(grh::op::bitXor, "consume_indexed_reads",
               {graph.opResults(read0).front(), graph.opResults(read1).front()}, indexedReads);
    graph.bindOutputPort("indexed_reads", indexedReads);
    const auto whole = graph.createTemporaryValue(bankType);
    const auto wholeRead = fixture.op(grh::op::registerReadPort, "bank_whole_read", {}, whole);
    graph.setAttr(wholeRead, "regSymbol", std::string("bank"));
    const auto firstIndex = fixture.literal("first_index", fixture.bit, "1'h0");
    const auto firstLeaf = graph.createTemporaryValue(fixture.byte);
    const auto projection = fixture.op(grh::op::sliceArray, "bank_whole_first", {whole, firstIndex}, firstLeaf);
    (void)projection;
    graph.bindOutputPort("bank_first", firstLeaf);

    const auto singletonType = LogicalType{ValueType::Logic, 8, false, LogicDomain::TwoState, {1, 1}};
    fixture.reg("singleton", "8'h5A", singletonType);
    auto singleInput = fixture.input("single_input", fixture.byte);
    for (int i = 0; i < 10; ++i) {
        const auto next = graph.createTemporaryValue(fixture.byte);
        fixture.op(grh::op::mux, "scalar_mux_" + std::to_string(i), {laneEnable, singleInput, selectedData}, next);
        singleInput = next;
    }
    fixture.write("singleton_write", "singleton", 0, {enable, singleInput, clock});
    const auto singletonIndex = fixture.literal("singleton_index", fixture.bit, "1'h0");
    const auto singletonResult = graph.createTemporaryValue(fixture.byte);
    const auto singletonRead = fixture.op(grh::op::registerReadArrayPort, "singleton_read",
                                          {singletonIndex, singletonIndex}, singletonResult);
    graph.setAttr(singletonRead, "regSymbol", std::string("singleton"));
    const auto singletonUse = graph.createTemporaryValue(fixture.byte);
    fixture.op(grh::op::bitNot, "consume_singleton_read", {singletonResult}, singletonUse);
    graph.bindOutputPort("singleton_value", singletonUse);

    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"}) run(design, pass);
    require(run(design, "grhsim-simplify-state"), "Purely addressed register arrays were not scalarized");
    run(design, "grhsim-simplify-verify");

    auto& optimized = *design.findGraph("dut");
    const auto low = optimized.findOperation("bank$0");
    const auto high = optimized.findOperation("bank$1");
    const bool indexedReadsOk = low && high && optimized.opResults(read0).size() == 1 &&
        optimized.opResults(read1).size() == 1 && optimized.valueShape(optimized.opResults(read0).front()).empty() &&
        readAttribute<std::string>(optimized, read0, "regSymbol") == "bank$0" &&
        readAttribute<std::string>(optimized, read1, "regSymbol") == "bank$1" &&
        !optimized.opAttrRange(read0).find(simplify::readConstantIndicesAttr) &&
        !optimized.opAttrRange(read0).find(simplify::readInBoundsAttr);
    if (!indexedReadsOk)
        std::cerr << "array split debug: low=" << static_cast<bool>(low) << " high=" << static_cast<bool>(high)
                  << " read0Kind=" << static_cast<uint32_t>(optimized.opKind(read0))
                  << " read0Symbol=" << readAttribute<std::string>(optimized, read0, "regSymbol").value_or("<none>")
                  << " read0ConstantIndices=" << static_cast<bool>(optimized.opAttrRange(read0).find(simplify::readConstantIndicesAttr))
                  << " read0InBounds=" << static_cast<bool>(optimized.opAttrRange(read0).find(simplify::readInBoundsAttr))
                  << " read1Symbol=" << readAttribute<std::string>(optimized, read1, "regSymbol").value_or("<none>") << '\n';
    require(indexedReadsOk, "Static indexed reads retained array axes or stale index attributes");
    require(slang::SVInt::fromString(grh::stateInitSpec(optimized, low).front().value).as<uint64_t>() == 0xB2 &&
            slang::SVInt::fromString(grh::stateInitSpec(optimized, high).front().value).as<uint64_t>() == 0xA1,
            "Array initializer leaves were extracted in the wrong packed bit order");
    require(optimized.opKind(wholeRead) == grh::op::arrayCreate &&
            optimized.opKind(projection) == grh::op::sliceArray && optimized.findOperation("singleton$0") &&
            readAttribute<std::string>(optimized, singletonRead, "regSymbol") == "singleton$0",
            "Whole reads, static aggregate projections, or single-element axes were not rewritten");

    const auto writerData = [&](std::string_view state, int64_t order) -> std::string {
        for (const auto operation : optimized.operations()) {
            if (optimized.opKind(operation) != wolvrix::lib::dialect::grhsim::op::registerWritePort) continue;
            if (readAttribute<std::string>(optimized, operation, "regSymbol") != state ||
                readAttribute<int64_t>(optimized, operation, "writerOrder") != order)
                continue;
            const auto data = optimized.opOperands(operation)[2];
            const auto producer = optimized.valueDef(data);
            if (!producer || optimized.opKind(producer) != grh::op::constant) return {};
            return readAttribute<std::string>(optimized, producer, "constValue").value_or("");
        }
        return {};
    };
    const auto writerLow = writerData("bank$0", 0);
    OperationId highWriter;
    for (const auto operation : optimized.operations())
        if (optimized.opKind(operation) == wolvrix::lib::dialect::grhsim::op::registerWritePort &&
            readAttribute<std::string>(optimized, operation, "regSymbol") == "bank$1")
            highWriter = operation;
    const auto highWriterOperands = optimized.opOperands(highWriter);
    const auto highDataProducer = optimized.valueDef(highWriterOperands[2]);
    const auto muxOperands = optimized.opOperands(highDataProducer);
    const auto constantText = [&](ValueId value) {
        const auto producer = optimized.valueDef(value);
        return producer ? readAttribute<std::string>(optimized, producer, "constValue").value_or("") : std::string{};
    };
    require(writerLow == "8'hd4" && highWriter &&
            readAttribute<int64_t>(optimized, highWriter, "writerOrder") == 1 &&
            optimized.opKind(highDataProducer) == grh::op::mux && muxOperands.size() == 3 &&
            constantText(muxOperands[1]) == "8'h7d" && constantText(muxOperands[2]) == "8'hc3",
            "Whole-array writes or later indexed writes lost leaf data or writer order");

    Design dynamicDesign;
    StateFixture dynamicFixture(dynamicDesign);
    auto& dynamicGraph = dynamicFixture.graph;
    const auto dynamicClock = dynamicFixture.input("clock");
    const auto dynamicIndex = dynamicFixture.input("index");
    const auto dynamicEnable = dynamicFixture.literal("enable", dynamicFixture.bit, "1'h1");
    dynamicFixture.reg("dynamic_read", "16'h0000", bankType);
    const auto dynamicReadValue = dynamicGraph.createTemporaryValue(fixture.byte);
    const auto dynamicRead = dynamicFixture.op(grh::op::registerReadArrayPort, "dynamic_read_port",
                                               {dynamicIndex}, dynamicReadValue);
    dynamicGraph.setAttr(dynamicRead, "regSymbol", std::string("dynamic_read"));
    dynamicGraph.bindOutputPort("dynamic_read_value", dynamicReadValue);
    const auto dynamicData = dynamicFixture.input("dynamic_data", dynamicFixture.byte);
    dynamicFixture.write("dynamic_write", "dynamic_read", 0,
                         {dynamicEnable, dynamicIndex, dynamicData, dynamicClock}, grh::op::registerWriteArrayPort);

    dynamicFixture.reg("dynamic_update", "16'h0000", bankType);
    dynamicGraph.addDeclaredSymbol(dynamicGraph.operationSymbol(dynamicGraph.findOperation("dynamic_update")));
    const auto base = dynamicFixture.literal("base", bankType, "16'h0000");
    const std::array update{grh::CombArrayUpdateEntry{dynamicEnable, std::span(&dynamicIndex, 1), dynamicData}};
    const auto updated = grh::createCombArrayUpdate(dynamicGraph, base, update);
    dynamicFixture.write("dynamic_update_write", "dynamic_update", 0,
                         {dynamicEnable, updated, dynamicClock});
    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"}) run(dynamicDesign, pass);
    run(dynamicDesign, "grhsim-simplify-state");
    require(dynamicGraph.findOperation("dynamic_read") && dynamicGraph.findOperation("dynamic_update") &&
            dynamicGraph.opKind(dynamicGraph.findOperation("dynamic_read_port")) == grh::op::registerReadArrayPort,
            "Dynamic array reads or combArrayUpdate writes were incorrectly scalarized");

    Design deadDesign;
    StateFixture deadFixture(deadDesign);
    auto& deadGraph = deadFixture.graph;
    const auto deadClock = deadFixture.input("clock");
    const auto deadEnable = deadFixture.literal("enable", deadFixture.bit, "1'h1");
    deadFixture.reg("dead_bank", "16'h0000", bankType);
    const auto deadData = deadFixture.literal("dead_data", packed16, "16'h1234");
    deadFixture.write("dead_bank_write", "dead_bank", 0, {deadEnable, deadData, deadClock});
    const auto deadIndex = deadFixture.literal("dead_index", deadFixture.bit, "1'h0");
    const auto deadResult = deadGraph.createTemporaryValue(deadFixture.byte);
    const auto deadRead = deadFixture.op(grh::op::registerReadArrayPort, "dead_bank_read", {deadIndex}, deadResult);
    deadGraph.setAttr(deadRead, "regSymbol", std::string("dead_bank"));
    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"}) run(deadDesign, pass);
    run(deadDesign, "grhsim-simplify-state");
    require(!deadGraph.findOperation("dead_bank") && !deadGraph.findOperation("dead_bank_write") &&
            !deadGraph.findOperation("dead_bank_read"),
            "Dead array read ports did not expose their state to S-20 cleanup");

    for (const int leaves : {64, 65}) {
        Design limit;
        StateFixture bank(limit);
        bank.reg("table", "'0", {ValueType::Logic, leaves * 8, false, LogicDomain::TwoState, {leaves}});
        const auto index = bank.literal("at_zero", bank.byte, "8'h00");
        bank.write("store", "table", 0, {bank.input("en"), index, bank.input("d", bank.byte), bank.input("clk")},
                   grh::op::registerWriteArrayPort);
        const auto value = bank.read("table", {index}, false);
        const auto output = bank.graph.createTemporaryValue(bank.byte);
        bank.op(grh::op::bitNot, "observe", {value}, output);
        bank.graph.bindOutputPort("out", output);
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-state"})
            run(limit, pass);
        require(bool(bank.graph.findOperation("table$0")) == (leaves == 64) &&
                bool(bank.graph.findOperation("table")) == (leaves == 65),
                "Split static arrays up to and including 64 leaves");
    }

    Design disabled;
    StateFixture disabledFixture(disabled);
    disabledFixture.reg("kept_bank", "16'h0000", bankType);
    const auto disabledIndex = disabledFixture.literal("index", disabledFixture.bit, "1'h0");
    const auto disabledValue = disabledFixture.graph.createTemporaryValue(disabledFixture.byte);
    const auto disabledRead = disabledFixture.op(grh::op::registerReadArrayPort, "kept_read",
                                                 {disabledIndex}, disabledValue);
    disabledFixture.graph.setAttr(disabledRead, "regSymbol", std::string("kept_bank"));
    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"}) run(disabled, pass);
    run(disabled, "grhsim-simplify-state", {"-split-arrays=0"});
    require(disabledFixture.graph.findOperation("kept_bank") &&
            disabledFixture.graph.opKind(disabledRead) == grh::op::registerReadArrayPort,
            "The split-arrays ablation option did not retain the original array state");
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
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"})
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

void checkDpiLogicSignature()
{
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const auto input = f.input("data", f.byte);
    const auto decl = f.op(grh::op::dpicImport, "observe", {});
    graph.setAttr(decl, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(decl, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(decl, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(decl, "argsSigned", std::vector<bool>{false});
    graph.setAttr(decl, "argsType", std::vector<std::string>{"svLogicVecVal"});
    const auto call = f.op(grh::op::dpicCall, "invoke", {input});
    graph.setAttr(call, "targetImportSymbol", std::string("observe"));
    const auto valid = [&] { return sim::verifyDpiSignature(graph, call, 0).empty(); };
    require(!valid(), "A logic vector requires the four-state DPI helpers");
    graph.setMetadata("grhsim.logicDpi", true);
    require(valid(), "A 4-bit logic vector must accept exactly 8 storage bits");
    graph.setAttr(decl, "argsType", std::vector<std::string>{"svLogic"});
    require(!valid(), "A scalar logic argument must have two storage bits");
    const auto one = f.input("one", f.bit);
    graph.replaceOperands(call, std::span(&one, 1));
    graph.setAttr(decl, "argsWidth", std::vector<int64_t>{1});
    graph.setAttr(decl, "argsType", std::vector<std::string>{"svLogicVecVal"});
    require(!valid(), "A packed logic argument must have both planes");
    graph.setAttr(decl, "argsType", std::vector<std::string>{"svBitVecVal"});
    require(valid(), "A single packed bit passes by pointer");
}

void checkStatelessDpiRounds()
{
    for (const bool stateless : {false, true}) {
        Design design;
        StateFixture f(design);
        auto& g = f.graph;
        const auto clk = f.input("clk");
        const auto en = f.literal("enabled", f.bit, "1'h1");
        const auto data = f.input("data", f.byte);
        f.reg("unused");
        f.write("write", "unused", 0, {en, data, clk});
        const auto decl = f.op(grh::op::dpicImport, "transform", {});
        g.setAttr(decl, "argsName", std::vector<std::string>{"in", "out"});
        g.setAttr(decl, "argsDirection", std::vector<std::string>{"input", "output"});
        g.setAttr(decl, "argsWidth", std::vector<int64_t>{8, 8});
        g.setAttr(decl, "argsSigned", std::vector<bool>{false, false});
        g.setAttr(decl, "hasReturn", false);
        const auto result = g.createTemporaryValue(f.byte);
        const auto call = f.op(grh::op::dpicCall, "invoke", {en, data}, result);
        g.setAttr(call, "targetImportSymbol", std::string("transform"));
        if (stateless) g.setAttr(call, "grhsim.stateless", true);
        g.bindOutputPort("result", result);
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize", "grhsim-simplify-state"})
            run(design, pass);
        require(g.findOperation("invoke") && bool(g.findOperation("unused")) == !stateless,
                "Stateless DPI must retain the call but allow unrelated state elimination");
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
        graph.setAttr(call, "grhsim.stateless", true);
        graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
        const auto generated = graph.createTemporaryValue(fixture.bit);
        fixture.op(grh::op::bitAnd, "gated_return", {returned, gate}, generated);
        fixture.reg("captured");
        fixture.read("captured");
        fixture.write("capture", "captured", 0, {enabled, one, generated});

        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"})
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
        for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"})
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

void checkEventIdentities(bool conflict)
{
    Design design;
    auto& graph = design.createGraph("dut");
    design.markAsTop("dut");
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    const auto input = [&](std::string_view name) {
        const auto v = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, v);
        return v;
    };
    const auto make = [&](OperationKind kind, std::initializer_list<ValueId> operands) {
        const auto op = graph.createTemporaryOperation(kind);
        for (auto v : operands) graph.addOperand(op, v);
        const auto result = graph.createTemporaryValue(bit);
        graph.addResult(op, result);
        return result;
    };
    const auto clk = input("clk");
    const auto rst = input("rst");
    const auto en = input("en");
    const auto gated = make(grh::op::bitAnd, {clk, en});
    const auto copy = make(grh::op::assign, {make(grh::op::assign, {clk})});
    const auto other = make(grh::op::bitAnd, {clk, en});
    const auto task = [&](std::initializer_list<ValueId> events) {
        const auto op = graph.createTemporaryOperation(grh::op::systemTask);
        graph.addOperand(op, en);
        for (auto v : events) graph.addOperand(op, v);
        graph.setAttr(op, "name", std::string("display"));
        graph.setAttr(op, "eventEdge", std::vector<std::string>(events.size(), "posedge"));
        return op;
    };
    const auto single = task({clk, copy});
    const auto multi = task({rst, gated, copy, other});
    run(design, "grhsim-simplify-import");
    run(design, "grhsim-simplify-normalize");
    const auto detector = [&](ValueId v) {
        for (const auto op : graph.operations())
            if (graph.opKind(op) == sim::op::edgeDetect && graph.opOperands(op).front() == v) return op;
        throw std::runtime_error("Missing detector");
    };
    const auto first = detector(clk);
    const auto pulse = graph.opResults(first).front();
    const auto aliasPulse = graph.opResults(detector(copy)).front();
    const auto dataUse = make(grh::op::bitNot, {aliasPulse});
    graph.bindOutputPort("inverted", dataUse);
    graph.setMetadata("f54.value-activities", std::vector<std::string>{
        graph.valueDisplayName(aliasPulse), "0.5", graph.valueDisplayName(pulse), "0.25"});
    graph.setAttr(first, simplify::sourceAttr, std::vector<std::string>{"z"});
    graph.setAttr(detector(copy), simplify::sourceAttr, std::vector<std::string>{"a"});
    if (conflict) {
        graph.setAttr(detector(copy), "prevInit", std::string("1'h1"));
        graph.setAttr(detector(other), "prevInit", std::string("1'h1"));
    }
    for (const auto pass : {"grhsim-simplify-share", "grhsim-simplify-cheapen"}) {
        run(design, pass);
        run(design, "grhsim-simplify-verify");
    }
    const auto count = [&](OperationKind kind) {
        return std::ranges::count_if(graph.operations(), [&](auto op) { return graph.opKind(op) == kind; });
    };
    if (conflict) {
        require(count(sim::op::edgeDetect) == 5 && detector(copy) != first && detector(gated) != detector(other),
                "Different initial histories collapsed across copies or CSE");
        return;
    }
    require(count(sim::op::edgeDetect) == 3 && count(grh::op::assign) == 0 && count(grh::op::bitAnd) == 1 &&
            count(grh::op::bitOr) == 2 && graph.opOperands(single).front() == pulse,
            "Duplicate detectors, fire gates or clock copies survived");
    require(readAttribute<std::vector<std::string>>(graph, first, simplify::sourceAttr) ==
            std::vector<std::string>{"a", "z"}, "Lost detector source annotations");
    require(graph.opOperands(graph.valueDef(dataUse)).front() == pulse &&
            std::get<std::vector<std::string>>(*graph.metadata("f54.value-activities")) ==
                std::vector<std::string>{graph.valueDisplayName(pulse), "0.25"},
            "A data use or activity annotation retained an obsolete detector");
    const auto outer = graph.opOperands(graph.valueDef(graph.opOperands(multi).front()));
    const auto inner = graph.opOperands(graph.valueDef(outer[0]));
    require(inner[0] == pulse && graph.valueDef(inner[1]) == detector(rst) &&
            graph.opKind(graph.valueDef(outer[1])) == sim::op::edgeDetect,
            "The rebuilt gate is not the sorted left fold");
}

void checkPackedLogic()
{
    using namespace wolvrix::grhsim_packed;
    // Truth tables indexed by the low pair in 0, X, Z, 1 order.
    constexpr Word inv[] = {3, 1, 1, 0};
    constexpr Word norm[] = {0, 1, 1, 3};
    constexpr Word aval[] = {0, 1, 0, 1};
    constexpr Word bval[] = {0, 1, 1, 0};
    for (Word a = 0; a < 4; ++a) {
        require(apply(Op::Pack, 1, aval[a], bval[a]) == a &&
                apply(Op::Value, 1, a) == aval[a] && apply(Op::Mask, 1, a) == bval[a] &&
                apply(Op::Known, 1, a) == (a == 3), "Bad packed conversion");
        require(apply(Op::Invert, 1, a) == inv[a] && apply(Op::Normalize, 1, a) == norm[a],
                "Bad packed unary logic");
        for (Word b = 0; b < 4; ++b) {
            const auto different = bval[a] || bval[b] ? 1 : a ^ b;
            require(apply(Op::Xor, 1, a, b) == different && apply(Op::Xnor, 1, a, b) == inv[different] &&
                    apply(Op::Equal, 1, a, b) == inv[different] && apply(Op::Unequal, 1, a, b) == different,
                    "Bad packed binary logic");
            const auto pair = apply(Op::Pack, 2, aval[a] | aval[b] << 1, bval[a] | bval[b] << 1);
            const auto both = norm[a] & norm[b];
            const auto either = norm[a] | norm[b];
            require(apply(Op::ReduceAnd, 2, pair) == both && apply(Op::ReduceNand, 2, pair) == inv[both] &&
                    apply(Op::ReduceOr, 2, pair) == either && apply(Op::ReduceNor, 2, pair) == inv[either],
                    "Bad packed reduction");
            for (Word c = 0; c < 4; ++c) {
                const auto merged = a == b && !bval[a] ? a : 1;
                const auto selected = c == 0 ? b : c == 3 ? a : merged;
                require(apply(Op::Select, 1, c, a, b) == selected, "Bad packed selector");
                if (a != 2 && b != 2 && c != 2)
                    require(apply(Op::SelectX, 1, c, a, b) == selected, "Bad Z-free selector");
            }
        }
    }
    for (unsigned width = 1; width <= 32; ++width) {
        const auto bits = (Word{1} << width) - 1;
        const auto a = UINT64_C(0x8f0295b6f0aa593c);
        const auto b = UINT64_C(0xf138ed327ff24dd8);
        const auto raw = apply(Op::Pack, width, a, b);
        const auto dirty = raw | ~(~Word{} >> (64 - 2 * width));
        require(apply(Op::Value, width, dirty) == (a & bits) &&
                apply(Op::Mask, width, dirty) == (b & bits) &&
                apply(Op::Known, width, dirty) == (a & ~b & bits), "Bad packed field width");
        for (Word rng : {a, b, ~a, ~b})
            require(randomize(width, raw, rng) == apply(Op::Pack, width, a & (~b | rng), b & ~a),
                    "Packed randomization changed known values, Z or seed bit order");
    }
    require(apply(Op::Equal, 2, 0x1, 0xa) == 0 && apply(Op::Unequal, 2, 0x1, 0xa) == 3,
            "Known mismatch must dominate an unknown comparison bit");
}

void checkPackedAliases()
{
    using Code = wolvrix::grhsim_packed::Op;
    Design design;
    StateFixture f(design);
    auto& graph = f.graph;
    const LogicalType pair{ValueType::Logic, 2, false, LogicDomain::TwoState, {}};
    const auto word = f.input("word", pair);
    const auto select = f.input("select", pair);
    const auto a = f.input("a");
    const auto b = f.input("b");
    const auto packed = [&](std::string_view name, Code code, std::initializer_list<ValueId> args) {
        const auto result = graph.createTemporaryValue(code == Code::Mask ? f.bit : pair);
        const auto id = f.op(sim::op::packedLogic, name, args, result);
        graph.setAttr(id, "packedOpcode", static_cast<int64_t>(code));
        return result;
    };
    const auto observe = [&](std::string name, ValueId v) {
        const auto output = graph.createTemporaryValue(graph.valueLogicalType(v));
        const auto id = f.op(grh::op::bitNot, name, {v}, output);
        graph.bindOutputPort(name + "_out", output);
        return id;
    };
    const auto low = graph.createTemporaryValue(f.bit);
    const auto slice = f.op(grh::op::sliceStatic, "low", {word}, low);
    graph.setAttr(slice, "sliceStart", int64_t{0});
    graph.setAttr(slice, "sliceEnd", int64_t{0});
    const auto mask = packed("mask", Code::Mask, {word});
    const auto repack = observe("repack", packed("join", Code::Pack, {low, mask}));
    const auto mixed = observe("mixed", packed("other", Code::Pack, {low, b}));
    const auto original = packed("source", Code::Pack, {a, b});
    const auto unpack = observe("unpack", packed("extract", Code::Mask, {original}));
    const auto same = observe("same", packed("same_x", Code::SelectX, {select, word, word}));
    const auto mayZ = observe("may_z", packed("same_z", Code::Select, {select, word, word}));
    const auto high = f.literal("high", pair, "2'b11");
    const auto chosen = observe("chosen", packed("choose", Code::Select, {high, word, original}));
    require(simplify::cheapenGraph(graph, 2), "Packed identities did not simplify");
    const auto source = [&](OperationId id) { return graph.opOperands(id).front(); };
    require(source(repack) == word && source(unpack) == b && source(same) == word && source(chosen) == word,
            "Lost a packed identity");
    require(source(mixed) != word && source(mayZ) != word, "Discarded an independent mask or Z merge");
    require(!simplify::cheapenGraph(graph, 2), "Packed aliases did not converge");

    const auto zero = f.literal("zero", f.bit, "1'b0");
    const auto one = f.literal("one", f.bit, "1'b1");
    const auto known = packed("known", Code::Pack, {one, zero});
    const auto z = packed("z", Code::Pack, {zero, one});
    graph.bindOutputPort("known_out", known);
    graph.bindOutputPort("z_out", z);
    require(simplify::eliminateGraph(graph, 2, true), "Shared packed literals did not fold");
    for (const auto v : {known, z})
        require(graph.opKind(graph.valueDef(v)) == grh::op::constant, "Shared inputs blocked a packed constant");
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
    for (const auto pass : {"grhsim-simplify-import", "grhsim-simplify-normalize"})
        run(design, pass);
    const auto operations = graph.operations();
    const auto fixed = std::ranges::find_if(operations, [&](OperationId id) { return graph.opKind(id) == simplify::fixedPoint; });
    require(fixed != operations.end(), "Expected a contracted true combinational loop");
    const auto unit = *fixed;
    const auto operands = graph.opOperands(unit);
    require(operands.size() == 2 && operands[0] != operands[1], "Expected two distinct fixed-point inputs");
    const auto before = std::vector<ValueId>(operands.begin(), operands.end());
    for (const auto pass : {"grhsim-simplify-fold", "grhsim-simplify-share", "grhsim-simplify-cheapen",
                            "grhsim-simplify-state", "grhsim-simplify-verify"})
        run(design, pass);
    require(std::ranges::equal(graph.opOperands(unit), before), "Optimization changed the fixed-point interface");
}
} // namespace

int main()
{
    try {
        checkSimplifyOptions();
        checkPackedLogic();
        checkPackedAliases();
        checkParallelDemands();
        checkArithmeticPrefixes();
        checkHierarchicalSimplification();
        checkElimination();
        checkPackedRegisters();
        checkBitplanes();
        checkBitplanesExtended();
        checkBitplaneMixedSortAndRepeatStateFreeze();
        checkLocalBitplaneRecovery();
        checkBooleanMux();
        checkDecoderReductions();
        checkPackedMaskedWords();
        checkShiftNetworks();
        checkDeclaredStateLiveness();
        checkBadGraph();
        checkDeadOperationBatch();
        checkUnsignedZeroComparison();
        checkProjection();
        checkFourStateMapping();
        checkMixedWidthFourStateMapping();
        checkMixedWidthComparisons();
        checkKnownStateMapping();
        checkPackedWriteMask();
        checkKnownArrayMapping();
        checkSignedStateIndexMapping();
        checkUnreadInitialXPairs();
        checkGuardedReadMapping();
        checkOptimizations();
        checkEventIdentities(false);
        checkEventIdentities(true);
        checkSharedReadPorts(8, false);
        checkSharedReadPorts(8, true);
        checkSharedReadPorts(129, true);
        checkStateOptimizations();
        checkNestedHolds();
        checkStatePipelines();
        checkArrayStateSplit();
        checkArrayViewFolding();
        checkSingleLeafAssignFolding();
        checkUnresolvedArrayArms();
        checkSingletonUpdatePriority();
        checkArrayFeedback();
        checkWriteSideEffect();
        checkDpiLogicSignature();
        checkStatelessDpiRounds();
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
