#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/store.hpp"
#include "transform/event_exemption.hpp"
#include "transform/pass_factory.hpp"
#include "transform/grhsim/grh-to-grhsim.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim/validation.hpp"
#include "transform/verify.hpp"

#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace transform = wolvrix::lib::transform;
namespace sim = transform::grhsim;

namespace {
using ::wolvrix::lib::core::OperationKind;

void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

::wolvrix::lib::core::LogicalType logic(int32_t width, std::vector<int64_t> shape = {})
{
    return {::wolvrix::lib::core::ValueType::Logic, width, false, ::wolvrix::lib::core::LogicDomain::FourState, std::move(shape)};
}

::wolvrix::lib::core::ValueId input(::wolvrix::lib::core::Graph& graph, std::string_view name, ::wolvrix::lib::core::LogicalType type)
{
    const auto value = graph.createValue(graph.internSymbol(name), type);
    graph.bindInputPort(name, value);
    return value;
}

::wolvrix::lib::core::ValueId constant(::wolvrix::lib::core::Graph& graph, ::wolvrix::lib::core::LogicalType type, std::string literal)
{
    const auto value = graph.createValue(type);
    const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant);
    graph.addResult(op, value);
    graph.setAttr(op, "constValue", std::move(literal));
    return value;
}

::wolvrix::lib::core::OperationId state(::wolvrix::lib::core::Graph& graph, std::string_view name, ::wolvrix::lib::core::LogicalType type, bool latch = false)
{
    const auto op = graph.createOperation(latch ? ::wolvrix::lib::dialect::grh::op::latch : ::wolvrix::lib::dialect::grh::op::registerDecl,
                                           graph.internSymbol(name));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, op, type);
    return op;
}

::wolvrix::lib::core::OperationId operation(::wolvrix::lib::core::Graph& graph, OperationKind kind, std::string_view name,
                           std::initializer_list<::wolvrix::lib::core::ValueId> operands,
                           std::initializer_list<::wolvrix::lib::core::ValueId> results = {})
{
    const auto op = graph.createOperation(kind, graph.internSymbol(name));
    for (const auto value : operands) graph.addOperand(op, value);
    for (const auto value : results) graph.addResult(op, value);
    return op;
}

bool convert(::wolvrix::lib::core::Design& design, sim::GrhToGrhsimOptions options = {}, bool* changed = nullptr)
{
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<sim::GrhToGrhsimPass>(std::move(options)));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (changed) *changed = result.changed;
    if (!result.success)
        for (const auto& entry : diagnostics.messages()) std::cerr << entry.message << '\n';
    return result.success;
}

bool verifies(::wolvrix::lib::core::Design& design)
{
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<transform::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    return manager.run(design, diagnostics).success;
}

std::size_t count(const ::wolvrix::lib::core::Graph& graph, OperationKind kind)
{
    std::size_t result = 0;
    for (const auto op : graph.operations()) result += graph.opKind(op) == kind;
    return result;
}

std::string checkpoint(const ::wolvrix::lib::core::Design& design)
{
    wolvrix::lib::core::StoreJson serializer;
    const auto json = serializer.storeToString(design);
    require(json.has_value(), "store failed");
    return *json;
}

void testEventExemption()
{
    using namespace wolvrix::lib;
    namespace op = dialect::grh::op;
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    graph.setMetadata("firrtl.version", std::string("4.2.0"));
    const auto clk = input(graph, "clock", logic(1));
    const auto reset = input(graph, "reset", logic(1));
    const auto en = input(graph, "enable", logic(1));
    const auto d = input(graph, "d", logic(1));
    const auto gateEnable = input(graph, "gateEnable", logic(1));
    const auto testEnable = input(graph, "testEnable", logic(1));
    const auto externalEnable = graph.createValue(graph.internSymbol("gate$E"), logic(1));
    const auto externalTestEnable = graph.createValue(graph.internSymbol("gate$TE"), logic(1));
    graph.setMetadata("firrtl.externalInstanceInputPorts", std::vector<std::string>{"gate$E", "gate$TE"});
    operation(graph, op::assign, "modelEnable", {gateEnable}, {externalEnable});
    operation(graph, op::assign, "modelTestEnable", {testEnable}, {externalTestEnable});
    const auto gatePredicate = graph.createValue(logic(1));
    operation(graph, op::bitOr, "modelPredicate", {externalEnable, externalTestEnable}, {gatePredicate});
    const auto gated = graph.createValue(logic(1));
    operation(graph, op::bitAnd, "gateClock", {clk, gatePredicate}, {gated});
    state(graph, "q", logic(1));
    const auto normal = operation(graph, op::registerWritePort, "normal", {en, d, gated, reset});
    const auto rst = operation(graph, op::registerWritePort, "rst", {reset, d, gated, reset});
    for (const auto writer : {normal, rst}) {
        graph.setAttr(writer, "regSymbol", std::string("q"));
        graph.setAttr(writer, "writerOrder", int64_t(writer == normal ? 0 : 1));
        graph.setAttr(writer, "firrtl.clockOperand", int64_t(2));
        graph.setAttr(writer, "firrtl.asyncResetOperand", int64_t(3));
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge", "posedge"});
    }
    graph.setAttr(rst, "firrtl.resetWriter", std::string("async"));
    state(graph, "jtag", logic(1));
    const auto stoppedClock = constant(graph, logic(1), "1'h0");
    const auto stopped = operation(graph, op::registerWritePort, "stopped", {en, d, stoppedClock});
    graph.setAttr(stopped, "regSymbol", std::string("jtag"));
    graph.setAttr(stopped, "writerOrder", int64_t(0));
    graph.setAttr(stopped, "firrtl.clockOperand", int64_t(2));
    graph.setAttr(stopped, "eventEdge", std::vector<std::string>{"posedge"});
    const auto one = constant(graph, logic(1), "1'h1");
    state(graph, "divider", logic(1));
    const auto derivedClock = graph.createValue(logic(1));
    const auto dividerRead = operation(graph, op::registerReadPort, "readDivider", {}, {derivedClock});
    graph.setAttr(dividerRead, "regSymbol", std::string("divider"));
    const auto inverted = graph.createValue(logic(1));
    operation(graph, op::bitNot, "divideByTwo", {derivedClock}, {inverted});
    const auto dividerWrite = operation(graph, op::registerWritePort, "writeDivider", {one, inverted, clk});
    state(graph, "downstream", logic(1));
    const auto downstream = operation(graph, op::registerWritePort, "writeDownstream", {en, d, derivedClock});
    for (const auto [writer, target] : {std::pair{dividerWrite, "divider"}, std::pair{downstream, "downstream"}}) {
        graph.setAttr(writer, "regSymbol", std::string(target));
        graph.setAttr(writer, "writerOrder", int64_t(0));
        graph.setAttr(writer, "firrtl.clockOperand", int64_t(2));
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    }
    const auto task = operation(graph, op::systemTask, "edgeCall", {en, d, clk});
    graph.setAttr(task, "name", std::string("display"));
    graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
    const auto run = [&](std::string_view expectedError = "") {
        core::PassManager manager;
        manager.addPass(std::make_unique<transform::EventExemptionPass>());
        core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (expectedError.empty()) {
            for (const auto& entry : diagnostics.messages())
                if (!result.success) std::cerr << entry.message << '\n';
        } else {
            require(std::ranges::any_of(diagnostics.messages(), [&](const auto& entry) {
                return entry.message.find("rst for q") != std::string::npos &&
                       entry.message.find(expectedError) != std::string::npos;
            }), "event-exemption did not identify the invalid writer and slot");
        }
        return result.success;
    };
    const auto reject = [&](std::string_view diagnostic) {
        const auto stamp = core::DesignStamp::capture(graph);
        require(!run(diagnostic) && stamp.matches(graph), "bad FIRRTL event role modified the graph");
    };
    graph.eraseAttr(rst, "firrtl.clockOperand");
    reject("firrtl.clockOperand");
    for (const int64_t slot : {0, 3, 7}) {
        graph.setAttr(rst, "firrtl.clockOperand", slot);
        reject(slot == 3 ? "firrtl.asyncResetOperand" : "firrtl.clockOperand");
    }
    graph.setAttr(rst, "firrtl.clockOperand", int64_t(2));
    graph.eraseAttr(rst, "firrtl.asyncResetOperand");
    reject("event tail not covered");
    graph.setAttr(rst, "firrtl.asyncResetOperand", int64_t(3));
    graph.setAttr(rst, "eventEdge", std::vector<std::string>{"negedge", "posedge"});
    reject("unsupported clock edge");
    graph.setAttr(rst, "eventEdge", std::vector<std::string>{"posedge", "posedge"});
    require(run(), "event-exemption failed");
    const auto stoppedEnable = graph.valueDef(graph.opOperands(stopped)[0]);
    require(stoppedEnable && graph.opKind(stoppedEnable) == op::constant &&
            slang::SVInt::fromString(*core::readAttribute<std::string>(graph, stoppedEnable, "constValue")) == 0,
            "stopped-clock writer lost its disabled gate");
    require(graph.opOperands(normal).size() == 3 && graph.opOperands(rst).size() == 3 &&
            graph.opOperands(rst)[0] == reset && graph.opOperands(normal)[0] != en,
            "gated normal or ungated async reset write lost its predicate");
    const auto guard = graph.valueDef(graph.opOperands(normal)[0]);
    require(guard && graph.opKind(guard) == op::bitAnd && graph.opOperands(guard)[0] == en,
            "gated writer lost its independent write enable");
    const auto combined = graph.valueDef(graph.opOperands(guard)[1]);
    require(combined && graph.opKind(combined) == op::bitOr &&
            graph.opOperands(combined)[0] == gateEnable && graph.opOperands(combined)[1] == testEnable,
            "gated writer did not use the source signals for the external enable and test enable");
    require(graph.opOperands(normal).back() == graph.opOperands(rst).back() &&
            graph.opOperands(normal).back() == graph.opOperands(task).back(), "exempt slots differ");
    require(graph.opOperands(downstream)[0] == en && graph.opOperands(dividerWrite)[1] == inverted,
            "derived-clock folding changed the enable or divider data path");
    require(verifies(design) && convert(design), "exempt graph did not verify and convert");
    const auto fire = graph.opOperands(downstream)[0];
    require(count(graph, dialect::grhsim::op::edgeDetect) == 0 &&
            graph.opOperands(normal)[0] == fire && graph.opOperands(task)[0] == fire &&
            graph.opOperands(downstream)[1] == en &&
            graph.opKind(graph.valueDef(fire)) == op::constant &&
            slang::SVInt::fromString(*core::readAttribute<std::string>(graph, graph.valueDef(fire), "constValue")) == 1 &&
            core::readAttribute<bool>(graph, task, "eventDriven") == true,
            "event-free conversion lost the implicit clock");
    const auto restored = core::Design::fromJsonString(checkpoint(design));
    const auto& restoredGraph = *restored.findGraph("top");
    require(sim::isEventFreeModel(restoredGraph) &&
            core::readAttribute<int64_t>(restoredGraph, restoredGraph.findOperation("normal"), "writerOrder") == 0 &&
            core::readAttribute<int64_t>(restoredGraph, restoredGraph.findOperation("rst"), "writerOrder") == 1,
            "event-free conversion checkpoint lost model identity or write order");
}

void testCompleteConversion()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top");
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    design.markAsTop("top");
    const auto clk = input(graph, "clk", logic(1));
    const auto reset = input(graph, "reset", logic(1));
    const auto data = input(graph, "data", logic(8));
    const auto one = constant(graph, logic(1), "1'b1");
    const auto index = constant(graph, logic(2), "2'd1");
    const auto mask8 = constant(graph, logic(8), "8'hff");
    const auto mask16 = constant(graph, logic(16), "16'hffff");
    const auto row = constant(graph, logic(16, {2}), "16'hbbaa");
    const auto unknown = constant(graph, logic(8), "8'b1x0z0011");
    graph.bindOutputPort("projected", unknown);
    const auto q = state(graph, "q", logic(8));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, q, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h01"}});
    const auto memory = state(graph, "memory", logic(32, {2, 2}));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, memory, {
        {::wolvrix::lib::dialect::grh::InitKind::Fill, "8'h12", {}, {}, 0, 4},
        {::wolvrix::lib::dialect::grh::InitKind::Fill, "8'h34", {}, {}, 1, 1},
    });
    const auto latch = state(graph, "latch", logic(8), true);
    const auto readValue = graph.createValue(graph.internSymbol("q_read"), logic(8));
    const auto read = operation(graph, ::wolvrix::lib::dialect::grh::op::registerReadPort, "read_q", {}, {readValue});
    graph.setAttr(read, "regSymbol", std::string("q"));
    graph.bindOutputPort("q", readValue);
    graph.addDeclaredSymbol(graph.getOperation(q).symbol());
    graph.addDeclaredSymbol(graph.getValue(readValue).symbol());
    const auto group = graph.addGenerateGroup(graph.internSymbol("gen"), graph.lookupSymbol("q"));
    graph.addGenerateGroupSymbol(group, graph.getOperation(q).symbol());

    const std::array kinds{::wolvrix::lib::dialect::grh::op::registerWritePort, ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort,
        ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
        ::wolvrix::lib::dialect::grh::op::registerFillPort, ::wolvrix::lib::dialect::grh::op::latchWritePort};
    const std::array expected{::wolvrix::lib::dialect::grhsim::op::registerWritePort, ::wolvrix::lib::dialect::grhsim::op::registerWriteMaskPort, ::wolvrix::lib::dialect::grhsim::op::registerWriteArrayPort, ::wolvrix::lib::dialect::grhsim::op::registerWriteArrayMaskPort, ::wolvrix::lib::dialect::grhsim::op::registerFillPort, ::wolvrix::lib::dialect::grhsim::op::latchWritePort};
    std::array<::wolvrix::lib::core::OperationId, 6> writers;
    for (std::size_t i = 0; i < kinds.size(); ++i)
    {
        writers[i] = graph.createOperation(kinds[i], graph.internSymbol("writer" + std::to_string(i)));
        const bool array = i == 2 || i == 3;
        graph.addOperand(writers[i], one);
        if (array) graph.addOperand(writers[i], index);
        graph.addOperand(writers[i], array ? row : data);
        if (i == 1 || i == 3 || i == 5) graph.addOperand(writers[i], array ? mask16 : mask8);
        if (i != 5)
        {
            graph.addOperand(writers[i], clk);
            graph.addOperand(writers[i], reset);
            graph.setAttr(writers[i], "eventEdge", std::vector<std::string>{"posedge", "negedge"});
        }
        const std::string target(i == 5 ? "latch" : i >= 2 ? "memory" : "q");
        graph.setAttr(writers[i], i == 5 ? "latchSymbol" : "regSymbol", target);
        writerOrder.assign(graph, writers[i], target);
        graph.setAttr(writers[i], "originModules", std::vector<std::string>{"top$registers"});
    }
    const auto taskCondition = constant(graph, logic(32), "32'h2");
    const auto task = operation(graph, ::wolvrix::lib::dialect::grh::op::systemTask, "monitor", {taskCondition, readValue, clk});
    graph.setAttr(task, "name", std::string("monitor"));
    graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(task, "clkPolarity", std::string("posedge"));
    graph.setAttr(task, "procKind", std::string("always_ff"));
    graph.setAttr(task, "hasTiming", true);
    const auto randomValue = graph.createValue(logic(32));
    const auto random = operation(graph, ::wolvrix::lib::dialect::grh::op::systemFunction, "random", {}, {randomValue});
    graph.setAttr(random, "name", std::string("random"));
    graph.setAttr(random, "sampleId", std::string("original-random"));
    const auto random2Value = graph.createValue(logic(32));
    const auto random2 = operation(graph, ::wolvrix::lib::dialect::grh::op::systemFunction, "random2", {}, {random2Value});
    graph.setAttr(random2, "name", std::string("random"));
    const auto pureValue = graph.createValue(logic(8));
    const auto pure = operation(graph, ::wolvrix::lib::dialect::grh::op::systemFunction, "clog2", {data}, {pureValue});
    graph.setAttr(pure, "name", std::string("clog2"));

    const auto imported = operation(graph, ::wolvrix::lib::dialect::grh::op::dpicImport, "dpi", {});
    graph.setAttr(imported, "argsName", std::vector<std::string>{"io", "out", "in"});
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"inout", "output", "input"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{16, 32, 8});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false, false, true});
    graph.setAttr(imported, "argsType", std::vector<std::string>{"shortint", "int", "byte"});
    graph.setAttr(imported, "hasReturn", true);
    graph.setAttr(imported, "returnWidth", int64_t{8});
    graph.setAttr(imported, "returnSigned", false);
    graph.setAttr(imported, "returnType", std::string("byte"));
    const auto returned = graph.createValue(logic(8));
    const auto out = graph.createValue(logic(32));
    const auto inout = graph.createValue(logic(16));
    const auto call = operation(graph, ::wolvrix::lib::dialect::grh::op::dpicCall, "call", {one, data, row, clk}, {returned, out, inout});
    // The ABI rejects shaped DPI args. An explicit equal-width view supplies
    // the same bits while leaving the array producer's complete type intact.
    const auto flat = graph.createValue(logic(16));
    const auto view = operation(graph, ::wolvrix::lib::dialect::grh::op::assign, "dpi_view", {row}, {flat});
    graph.replaceOperand(call, 2, flat);
    graph.setAttr(call, "targetImportSymbol", std::string("dpi"));
    graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(call, "clkPolarity", std::string("posedge"));

    auto conflicting = design.clone();
    auto& conflictingGraph = *conflicting.findGraph("top");
    conflictingGraph.setAttr(conflictingGraph.findOperation("monitor"), "clkPolarity", std::string("negedge"));
    const auto conflictingStamp = ::wolvrix::lib::core::DesignStamp::capture(conflictingGraph);
    require(!convert(conflicting) && conflictingStamp.matches(conflictingGraph),
            "conflicting frontend clock annotation was accepted or partly converted");

    const auto sourceJson = checkpoint(design);
    const auto originalIdentity = design.instanceId();
    const auto oldStateCount = count(graph, ::wolvrix::lib::dialect::grh::op::registerDecl) + count(graph, ::wolvrix::lib::dialect::grh::op::latch);
    require(convert(design), "complete conversion failed");
    require(design.instanceId() == originalIdentity && design.findGraph("top") == &graph,
            "conversion replaced the original graph infrastructure");
    require(graph.opKind(read) == ::wolvrix::lib::dialect::grh::op::registerReadPort && graph.opResults(read)[0] == readValue,
            "conversion copied a common read/value");
    require(graph.opKind(view) == ::wolvrix::lib::dialect::grh::op::assign && graph.valueShape(row).size() == 1,
            "conversion discarded the array/packed view");
    for (std::size_t i = 0; i < writers.size(); ++i)
    {
        require(graph.opKind(writers[i]) == expected[i] && count(graph, expected[i]) == 1,
                "writer was omitted, copied or converted to the wrong op");
        const std::array expectedOrders{int64_t{0}, int64_t{1}, int64_t{0}, int64_t{1}, int64_t{2}, int64_t{0}};
        require(::wolvrix::lib::core::readAttribute<int64_t>(graph, writers[i], "writerOrder") == expectedOrders[i], "writer priority changed");
        require(!graph.getOperation(writers[i]).attr("eventEdge"), "writer retained raw events");
        if (i != 5) require(::wolvrix::lib::dialect::grhsim::isFire(graph, graph.opOperands(writers[i])[0]), "writer did not get an explicit fire");
    }
    require(count(graph, ::wolvrix::lib::dialect::grh::op::registerDecl) + count(graph, ::wolvrix::lib::dialect::grh::op::latch) == oldStateCount,
            "conversion synthesized monitor/event history declarations");
    require(graph.opKind(task) == ::wolvrix::lib::dialect::grhsim::op::systemTask && graph.opKind(call) == ::wolvrix::lib::dialect::grhsim::op::dpicCall &&
            graph.opKind(random) == ::wolvrix::lib::dialect::grhsim::op::systemFunction && graph.opKind(pure) == ::wolvrix::lib::dialect::grhsim::op::systemFunction,
            "system/DPI operations were not converted");
    const auto normalizedCondition = graph.opOperands(task)[1];
    require(graph.valueWidth(normalizedCondition) == 1 &&
            graph.opKind(graph.valueDef(normalizedCondition)) == ::wolvrix::lib::dialect::grh::op::reduceOr &&
            graph.opOperands(graph.valueDef(normalizedCondition))[0] == taskCondition,
            "wide call condition was truncated instead of testing nonzero");
    const auto normalizedInput = graph.opOperands(call)[2];
    require(graph.valueSigned(normalizedInput) && graph.valueWidth(normalizedInput) == 8 &&
            graph.opKind(graph.valueDef(normalizedInput)) == ::wolvrix::lib::dialect::grh::op::assign &&
            graph.opOperands(graph.valueDef(normalizedInput))[0] == data && !graph.valueSigned(data),
            "DPI signedness view changed the original producer or was omitted");
    require(!graph.getOperation(task).attr("clkPolarity") && !graph.getOperation(call).attr("clkPolarity"),
            "converted calls retained redundant raw clock annotations");
    require(::wolvrix::lib::core::readAttribute<std::string>(graph, random, "sampleId") == "original-random" &&
            ::wolvrix::lib::core::readAttribute<std::string>(graph, random2, "sampleId") != ::wolvrix::lib::core::readAttribute<std::string>(graph, random, "sampleId"),
            "sample identity changed or independent samples were merged");
    require(!::wolvrix::lib::core::canCseOperation(graph, random) && ::wolvrix::lib::core::canCseOperation(graph, pure), "function effects were lost");
    for (const auto op : graph.operations())
        require(!graph.getOperation(op).attr(sim::kPartition), "conversion created virtual partitions");
    for (const auto value : graph.values())
        require(graph.valueType(value) != ::wolvrix::lib::core::ValueType::Logic || graph.valueDomain(value) == ::wolvrix::lib::core::LogicDomain::TwoState,
                "conversion only changed an option instead of projecting the actual types");
    const auto projected = slang::SVInt::fromString(::wolvrix::lib::core::readAttribute<std::string>(graph, graph.valueDef(unknown), "constValue").value());
    require(!projected.hasUnknown() && projected.getRawPtr()[0] == 0x83, "X/Z projection changed known bits");
    const auto init = ::wolvrix::lib::dialect::grh::stateInitSpec(graph, memory);
    require(init.size() == 2 && init[0].start == 0 && init[0].count == 4 && init[1].start == 1 && init[1].count == 1,
            "initialization override order/ranges were lost");
    require(graph.validateDeclaredSymbols().empty() && graph.generateGroups()[0].symbols[0] == graph.getOperation(q).symbol(),
            "declaration/generate provenance was lost");
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
    bool changed = true;
    require(convert(design, {}, &changed) && !changed && stamp.matches(graph), "matching conversion rerun was not a no-op");
    auto restored = ::wolvrix::lib::core::Design::fromJsonString(checkpoint(design));
    require(verifies(restored) && convert(restored), "converted checkpoint did not round-trip/restart");
    auto source = ::wolvrix::lib::core::Design::fromJsonString(sourceJson);
    auto dryrun = source.clone();
    const auto sourceStamp = ::wolvrix::lib::core::DesignStamp::capture(*source.findGraph("top"));
    require(convert(dryrun) && sourceStamp.matches(*source.findGraph("top")) && checkpoint(source) == sourceJson,
            "isolated conversion changed the source design");
    require(count(*source.findGraph("top"), ::wolvrix::lib::dialect::grh::op::systemTask) == 1,
            "base call contract was modified through the clone");
}

void testHistoryInitialization()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("events");
    design.markAsTop("events");
    const auto clk = input(graph, "clk", logic(1));
    const auto one = constant(graph, logic(1), "1'b1");
    const auto q = state(graph, "q", logic(1));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, q, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "1'h1"}});
    const auto readValue = graph.createValue(logic(1));
    const auto read = operation(graph, ::wolvrix::lib::dialect::grh::op::registerReadPort, "read", {}, {readValue});
    graph.setAttr(read, "regSymbol", std::string("q"));
    const auto inverted = graph.createValue(logic(1));
    operation(graph, ::wolvrix::lib::dialect::grh::op::bitNot, "not", {clk}, {inverted});
    const auto unsupported = graph.createValue(logic(1));
    operation(graph, ::wolvrix::lib::dialect::grh::op::add, "add", {readValue, one}, {unsupported});
    const auto mismatch = state(graph, "mismatch", logic(1));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, mismatch, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h1"}});
    const auto mismatchValue = graph.createValue(logic(1));
    const auto mismatchRead = operation(graph, ::wolvrix::lib::dialect::grh::op::registerReadPort, "mismatch_read", {}, {mismatchValue});
    graph.setAttr(mismatchRead, "regSymbol", std::string("mismatch"));
    const std::array events{clk, inverted, readValue, unsupported, mismatchValue};
    std::array<::wolvrix::lib::core::OperationId, events.size()> tasks;
    for (std::size_t i = 0; i < events.size(); ++i)
    {
        tasks[i] = operation(graph, ::wolvrix::lib::dialect::grh::op::systemTask, "t" + std::to_string(i), {one, events[i]});
        graph.setAttr(tasks[i], "name", std::string("display"));
        graph.setAttr(tasks[i], "eventEdge", std::vector<std::string>{"both"});
    }
    require(convert(design), "history conversion failed");
    const std::array previous{"1'h0", "1'h1", "1'h1", "1'h0", "1'h0"};
    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        const auto detector = graph.valueDef(graph.opOperands(tasks[i])[0]);
        require(graph.opKind(detector) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect &&
                ::wolvrix::lib::core::readAttribute<std::string>(graph, detector, "prevInit") == previous[i], "history initialization differs from legacy");
        require(::wolvrix::lib::core::readAttribute<bool>(graph, detector, "prevInitFallback").value_or(false) == (i >= 3),
                "history fallback policy changed");
    }
}

void testSharedEventHelpers()
{
    for (const auto domain : {::wolvrix::lib::core::LogicDomain::TwoState, ::wolvrix::lib::core::LogicDomain::FourState}) {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("shared_events");
        design.markAsTop("shared_events");
        const auto clock = input(graph, "clock", logic(1));
        const auto enable = constant(graph, logic(1), "1'h1");
        std::vector<::wolvrix::lib::core::OperationId> tasks;
        for (const auto name : {"first", "second"}) {
            const auto task = operation(graph, ::wolvrix::lib::dialect::grh::op::systemTask, name, {enable, clock});
            graph.setAttr(task, "name", std::string("display"));
            graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
            tasks.push_back(task);
        }
        sim::GrhToGrhsimOptions options;
        options.logicDomain = domain;
        require(convert(design, options) && verifies(design), "shared event conversion failed");
        require(count(graph, ::wolvrix::lib::dialect::grhsim::op::edgeDetect) == 1 &&
                graph.opOperands(tasks[0])[0] == graph.opOperands(tasks[1])[0],
                "shared clock consumers acquired separate history helpers");
    }
}

void testSharedEventMetadataFanout()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("semantic_events");
    design.markAsTop("semantic_events");
    const auto clock = input(graph, "clk", logic(1));
    const auto data = input(graph, "data", logic(8));
    const auto enable = constant(graph, logic(1), "1'b1");
    auto& tree = graph.getOrCreateSemanticTree("fanout.fir", "Fanout", "semantic_events");
    const auto clockNode = graph.addSemanticNode({0, tree.root(), "clock", {}, {clock}});
    const auto dataNode = graph.addSemanticNode({0, tree.root(), "data", {}, {data}});
    std::array<::wolvrix::lib::core::OperationId, 2> writers;
    std::array<::wolvrix::lib::core::SemanticId, 2> nextNodes;
    std::array<::wolvrix::lib::core::SemanticBinding, 2> bindings;
    for (std::size_t i = 0; i < writers.size(); ++i) {
        const auto name = "q" + std::to_string(i);
        state(graph, name, logic(8));
        const auto writer = operation(graph, ::wolvrix::lib::dialect::grh::op::registerWritePort, name + "_write", {enable, data, clock});
        graph.setAttr(writer, "regSymbol", name);
        graph.setAttr(writer, "writerOrder", int64_t{0});
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        const auto node = graph.addSemanticNode({0, tree.root(), name + "_next", {writer}, {}});
        graph.addSemanticBoundaryUse({dataNode, node, data, writer, 1, "data"});
        graph.addSemanticBoundaryUse({clockNode, node, clock, writer, 2, "clock"});
        const ::wolvrix::lib::core::SemanticBinding binding{.semantic = node, .role = ::wolvrix::lib::core::SemanticBindingRole::RegisterNext,
            .value = data, .operation = writer, .sourceWidth = 8};
        graph.addSemanticBinding(binding);
        writers[i] = writer;
        nextNodes[i] = node;
        bindings[i] = binding;
    }
    require(convert(design) && verifies(design), "annotated writer conversion failed");
    require(count(graph, ::wolvrix::lib::dialect::grhsim::op::edgeDetect) == 1 && graph.validateSemanticBindings().empty(),
            "conversion lost the shared edge detector or invalidated a source binding");
    const auto pulse = graph.opOperands(writers.front()).front();
    const auto detector = graph.valueDef(pulse);
    require(graph.opKind(detector) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect &&
            std::ranges::is_permutation(graph.opSemanticIds(detector), std::array{clockNode, nextNodes[0], nextNodes[1]}),
            "shared edge detector lost a source Node");
    for (std::size_t i = 0; i < writers.size(); ++i) {
        const auto writer = writers[i];
        const auto node = nextNodes[i];
        const auto uses = graph.semanticBoundaryUsesForNode(node);
        require(graph.opKind(writer) == ::wolvrix::lib::dialect::grhsim::op::registerWritePort &&
                graph.opOperands(writer).front() == pulse &&
                !graph.opAttrRange(writer).find("firrtl.clockOperand") &&
                std::ranges::equal(graph.opSemanticIds(writer), std::array{node}) &&
                graph.semanticBindingsForNode(node) == std::vector{bindings[i]},
                "simulation writer changed the register endpoint");
        require(std::ranges::is_permutation(uses, std::array{
            ::wolvrix::lib::core::SemanticBoundaryUse{dataNode, node, data, writer, 2, "data"},
            ::wolvrix::lib::core::SemanticBoundaryUse{clockNode, node, clock, detector, 0, "clock"},
        }), "conversion lost explicit data or clock boundary evidence");
    }
    const auto json = checkpoint(design);
    auto restored = ::wolvrix::lib::core::Design::fromJsonString(json);
    require(verifies(restored) && checkpoint(restored) == json, "annotated conversion changed after JSON round trip");
}

void testFourStateAndUndriven()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("four");
    design.markAsTop("four");
    const auto value = constant(graph, logic(8, {2}), "8'b1x0z0011");
    graph.bindOutputPort("array", value);
    require(convert(design, {"", ::wolvrix::lib::core::LogicDomain::FourState}), "FourState conversion failed");
    const auto bits = slang::SVInt::fromString(::wolvrix::lib::core::readAttribute<std::string>(graph, graph.valueDef(value), "constValue").value());
    require(bits.hasUnknown() && graph.valueDomain(value) == ::wolvrix::lib::core::LogicDomain::FourState,
            "FourState projection silently erased X/Z");
    require(!convert(design), "different conversion policy silently reused a checkpoint");
    ::wolvrix::lib::core::Design undriven;
    auto& zero = undriven.createGraph("zero");
    undriven.markAsTop("zero");
    const auto output = zero.createValue(zero.internSymbol("zero_output"), logic(8));
    zero.bindOutputPort("output", output);
    require(convert(undriven) && zero.opKind(zero.valueDef(output)) == ::wolvrix::lib::dialect::grh::op::constant,
            "legacy undriven TwoState zero was not materialized");
}

void testFailuresAndFactory()
{
    for (const auto kind : {::wolvrix::lib::dialect::grh::op::instance,
                            ::wolvrix::lib::dialect::grh::op::blackbox,
                            ::wolvrix::lib::dialect::grh::op::xmrRead,
                            ::wolvrix::lib::dialect::grh::op::xmrWrite})
    {
        ::wolvrix::lib::core::Design design;
        auto& graph = design.createGraph("bad");
        design.markAsTop("bad");
        operation(graph, kind, "hierarchy", {});
        const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
        require(!convert(design) && stamp.matches(graph) && sim::simulationStage(graph).empty(),
                "unsupported hierarchy was partly converted");
    }
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("bad_event");
    design.markAsTop("bad_event");
    const auto clock = input(graph, "clk", logic(2));
    const auto one = constant(graph, logic(1), "1'h1");
    const auto task = operation(graph, ::wolvrix::lib::dialect::grh::op::systemTask, "task", {one, clock});
    graph.setAttr(task, "name", std::string("display"));
    graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
    require(!convert(design) && stamp.matches(graph), "malformed event was partly converted");
    for (const int64_t order : {int64_t{0}, int64_t{-1}})
    {
        ::wolvrix::lib::core::Design invalid;
        auto& invalidGraph = invalid.createGraph("bad_priority");
        invalid.markAsTop("bad_priority");
        const auto clk = input(invalidGraph, "clk", logic(1));
        const auto one = constant(invalidGraph, logic(1), "1'h1");
        const auto data = input(invalidGraph, "data", logic(8));
        state(invalidGraph, "q", logic(8));
        for (int i = 0; i < 2; ++i)
        {
            const auto writer = operation(invalidGraph, ::wolvrix::lib::dialect::grh::op::registerWritePort,
                "writer" + std::to_string(i), {one, data, clk});
            invalidGraph.setAttr(writer, "regSymbol", std::string("q"));
            invalidGraph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
            invalidGraph.setAttr(writer, "writerOrder", order);
        }
        const auto invalidStamp = ::wolvrix::lib::core::DesignStamp::capture(invalidGraph);
        require(!convert(invalid) && invalidStamp.matches(invalidGraph),
                "duplicate or negative writerOrder was accepted or partly converted");
    }
    std::string error;
    const std::array<std::string_view, 2> args{"-top=bad_event", "-logic-domain=4state"};
    require(transform::makePass("grh-to-grhsim", args, error) != nullptr, "factory registration missing");
    const std::array<std::string_view, 1> bad{"-logic-domain=invalid"};
    require(!transform::makePass("grh-to-grhsim", bad, error) && !error.empty(), "unknown option accepted");
}

void testCallPreflightAndNonLogicState()
{
    for (const auto& [key, value] : std::vector<std::pair<std::string, ::wolvrix::lib::core::AttributeValue>>{
             {"procKind", int64_t{2}}, {"procKind", std::string{}}, {"hasTiming", std::string("yes")},
             {"TriggerSpec", std::string("clock")}, {"clkPolarity", std::string("posedge")}})
    {
        ::wolvrix::lib::core::Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto one = constant(graph, logic(1), "1'h1");
        const auto task = operation(graph, ::wolvrix::lib::dialect::grh::op::systemTask, "task", {one});
        graph.setAttr(task, "name", std::string("display"));
        graph.setAttr(task, key, value);
        const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
        require(!convert(design) && stamp.matches(graph), "bad call attribute was rejected after mutation");
    }
    for (const auto& [key, value] : std::vector<std::pair<std::string, ::wolvrix::lib::core::AttributeValue>>{
             {"sampleId", int64_t{2}}, {"sampleScope", std::string{}}, {"hasSideEffects", std::string("yes")}})
    {
        ::wolvrix::lib::core::Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto result = graph.createValue(logic(32));
        const auto function = operation(graph, ::wolvrix::lib::dialect::grh::op::systemFunction, "random", {}, {result});
        graph.setAttr(function, "name", std::string("random"));
        graph.setAttr(function, key, value);
        const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
        require(!convert(design) && stamp.matches(graph), "bad sample attribute was rejected after mutation");
    }
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    for (const auto kind : {::wolvrix::lib::core::ValueType::Real, ::wolvrix::lib::core::ValueType::String})
    {
        const auto type = ::wolvrix::lib::core::LogicalType{kind, 1, false, ::wolvrix::lib::core::LogicDomain::FourState, {}};
        const auto name = std::string(::wolvrix::lib::core::toString(kind));
        state(graph, name, type);
        const auto value = graph.createValue(type);
        const auto read = operation(graph, ::wolvrix::lib::dialect::grh::op::registerReadPort, name + "_read", {}, {value});
        graph.setAttr(read, "regSymbol", name);
        graph.bindOutputPort(name, value);
    }
    const auto data = constant(graph, logic(8), "8'h2");
    const auto result = graph.createValue(logic(8));
    const auto function = operation(graph, ::wolvrix::lib::dialect::grh::op::systemFunction, "external_clog2", {data}, {result});
    graph.setAttr(function, "name", std::string("clog2"));
    graph.setAttr(function, "hasSideEffects", true);
    require(convert(design) && verifies(design), "non-logic state conversion failed");
    require(!::wolvrix::lib::core::canCseOperation(graph, function) && ::wolvrix::lib::core::readAttribute<std::string>(graph, function, "sampleId"),
            "explicit side effect was discarded by the function whitelist");
    for (const auto kind : {::wolvrix::lib::core::ValueType::Real, ::wolvrix::lib::core::ValueType::String})
    {
        const auto declaration = graph.findOperation(::wolvrix::lib::core::toString(kind));
        require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration).kind == kind, "declared state kind lost");
        const auto init = ::wolvrix::lib::dialect::grh::explicitStateInitSpec(graph, declaration);
        require(init == ::wolvrix::lib::dialect::grh::InitSpec{{::wolvrix::lib::dialect::grh::InitKind::Constant, kind == ::wolvrix::lib::core::ValueType::Real ? "0" : ""}},
                "non-logic default initialization lost");
    }
}
void testFirrtlLiteralFormats()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const ::wolvrix::lib::core::LogicalType stringType{::wolvrix::lib::core::ValueType::String, 1, false, ::wolvrix::lib::core::LogicDomain::FourState, {}};
    const auto enable = input(graph, "enable", logic(1));
    const auto clock = input(graph, "clock", logic(1));
    const auto data = input(graph, "data", logic(8));
    const auto text = [&](std::string literal) { return constant(graph, stringType, std::move(literal)); };
    const auto printfTask = [&](std::string_view symbol, ::wolvrix::lib::core::ValueId format, std::string name = "write", bool firrtl = true) {
        const auto task = operation(graph, ::wolvrix::lib::dialect::grh::op::systemTask, symbol, {enable, format, data, clock});
        graph.setAttr(task, "name", std::move(name));
        graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
        if (firrtl) graph.setAttr(task, "firrtl.effectKind", std::string("printf"));
        return task;
    };
    const auto format = text("value=%0d %%\n");
    const auto formatOp = graph.valueDef(format);
    const auto task = printfTask("literal", format);
    const auto empty = text("");
    const auto emptyTask = printfTask("empty", empty);
    const std::string nulText("before\0after=%0d", sizeof("before\0after=%0d") - 1);
    const auto nul = text(nulText);
    const auto nulTask = printfTask("nul", nul);
    const auto shared = text("shared=%0d");
    const auto sharedTask = printfTask("shared_literal", shared);
    const auto sharedUser = printfTask("shared_display", shared, "display");
    const auto port = text("port=%0d");
    graph.bindOutputPort("format_port", port);
    const auto portTask = printfTask("port_literal", port);
    const auto declared = text("declared=%0d");
    graph.setValueSymbol(declared, graph.internSymbol("declared_format"));
    graph.addDeclaredSymbol(graph.valueSymbol(declared));
    printfTask("declared_literal", declared);
    const auto generated = text("generated=%0d");
    const auto generatedOp = graph.valueDef(generated);
    graph.setOpSymbol(generatedOp, graph.internSymbol("generated_format"));
    const auto group = graph.addGenerateGroup(graph.internSymbol("gen"), graph.internSymbol("format"));
    graph.addGenerateGroupSymbol(group, graph.operationSymbol(generatedOp));
    printfTask("generated_literal", generated);
    const auto aliasSource = text("alias=%0d");
    const auto alias = graph.createValue(stringType);
    operation(graph, ::wolvrix::lib::dialect::grh::op::assign, "format_alias", {aliasSource}, {alias});
    const auto aliasTask = printfTask("alias_task", alias);
    const auto dynamic = input(graph, "dynamic_format", stringType);
    const auto dynamicTask = printfTask("dynamic_task", dynamic);
    const auto ordinary = text("ordinary=%0d");
    const auto ordinaryTask = printfTask("ordinary_task", ordinary, "write", false);
    const auto fatal = text("fatal=%0d");
    const auto fatalTask = printfTask("fatal_task", fatal, "fatal");
    const auto annotated = text("annotated=%0d");
    const auto annotatedTask = printfTask("annotated_task", annotated);
    auto& tree = graph.getOrCreateSemanticTree("printf.fir", "Printf", "top");
    const auto formatNode = graph.addSemanticNode({0, tree.root(), "format", {graph.valueDef(annotated)}, {annotated}});
    const auto effectNode = graph.addSemanticNode({0, tree.root(), "effect", {annotatedTask}, {}});
    graph.addSemanticBoundaryUse({formatNode, effectNode, annotated, annotatedTask, 1, "format"});
    require(graph.opOperands(task)[1] == format && !graph.getOperation(task).attr(::wolvrix::lib::dialect::grhsim::kLiteralFormat),
            "base GRH printf representation changed before conversion");
    require(convert(design) && verifies(design), "FIRRTL literal format conversion failed");
    require(::wolvrix::lib::core::readAttribute<std::string>(graph, task, ::wolvrix::lib::dialect::grhsim::kLiteralFormat) == "value=%0d %%\n" &&
            graph.opOperands(task).size() == 3 && graph.opOperands(task)[1] == enable &&
            graph.opOperands(task)[2] == data && ::wolvrix::lib::dialect::grhsim::isFire(graph, graph.opOperands(task)[0]),
            "literal format extraction changed payload, enable or fire");
    require(::wolvrix::lib::core::readAttribute<std::string>(graph, emptyTask, ::wolvrix::lib::dialect::grhsim::kLiteralFormat) == std::string{} &&
            ::wolvrix::lib::core::readAttribute<std::string>(graph, nulTask, ::wolvrix::lib::dialect::grhsim::kLiteralFormat) == nulText,
            "empty or embedded-NUL format bytes were lost");
    const auto alive = [&](::wolvrix::lib::core::ValueId value) {
        const auto values = graph.values(); return std::find(values.begin(), values.end(), value) != values.end();
    };
    require(!alive(format) && !alive(empty) && !alive(nul), "unused extracted constants were retained");
    require(alive(shared) && alive(port) && alive(declared) && alive(generated) && alive(aliasSource),
            "format cleanup removed a shared value, port or symbol anchor");
    require(alive(annotated) && ::wolvrix::lib::core::readAttribute<std::string>(graph, annotatedTask, ::wolvrix::lib::dialect::grhsim::kLiteralFormat) == "annotated=%0d" &&
            graph.semanticBoundaryUsesForNode(effectNode) == std::vector<::wolvrix::lib::core::SemanticBoundaryUse>{
                {formatNode, effectNode, annotated, annotatedTask, std::numeric_limits<uint32_t>::max(), "format"}},
            "literal-format extraction lost semantic source evidence");
    require(graph.opOperands(sharedUser)[2] == shared && graph.opOperands(sharedTask).size() == 3 &&
            graph.opOperands(portTask).size() == 3, "shared/public literal extraction was skipped");
    for (const auto unchanged : {aliasTask, dynamicTask, ordinaryTask, fatalTask})
        require(!graph.getOperation(unchanged).attr(::wolvrix::lib::dialect::grhsim::kLiteralFormat) && graph.opOperands(unchanged).size() == 4,
                "dynamic, aliased or non-printf-write task was rewritten");

    ::wolvrix::lib::core::Design invalid;
    auto& badGraph = invalid.createGraph("top"); invalid.markAsTop("top");
    const auto one = constant(badGraph, logic(1), "1'h1");
    const auto bad = operation(badGraph, ::wolvrix::lib::dialect::grh::op::systemTask, "bad", {one});
    badGraph.setAttr(bad, "name", std::string("write"));
    badGraph.setAttr(bad, ::wolvrix::lib::dialect::grhsim::kLiteralFormat, std::string{});
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(badGraph);
    require(!convert(invalid) && stamp.matches(badGraph), "reserved base format attribute mutated before rejection");
}
} // namespace

int main()
{
    try
    {
        testEventExemption();
        testCompleteConversion();
        testHistoryInitialization();
        testSharedEventHelpers();
        testSharedEventMetadataFanout();
        testFourStateAndUndriven();
        testFailuresAndFactory();
        testCallPreflightAndNonLogicState();
        testFirrtlLiteralFormats();
    }
    catch (const std::exception& exception)
    {
        std::cerr << exception.what() << '\n';
        return 1;
    }
    return 0;
}
