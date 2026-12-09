#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/activity_schedule.hpp"
#include "transform/clock_gate_fold.hpp"
#include "transform/repcut.hpp"
#include "transform/verify.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
namespace grh = wolvrix::lib::dialect::grh;

namespace
{
    void check(bool condition, const char *message)
    {
        if (!condition) throw std::runtime_error(message);
    }

    void emitFixture(Design &design, const std::filesystem::path &output)
    {
        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{.path = "top"}));
        PassDiagnostics passDiagnostics;
        check(manager.run(design, passDiagnostics).success, "clock gate fixture scheduling failed");
        EmitOptions options;
        options.session = &session;
        options.outputDir = output.string();
        options.attributes = {{"perf", "off"}, {"waveform", "off"}};
        EmitDiagnostics diagnostics;
        wolvrix::lib::emit::EmitGrhSimCpp emitter(&diagnostics);
        const auto result = emitter.emit(design, options);
        if (!result.success)
            for (const auto &diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
        check(result.success, "clock gate fixture emission failed");
    }

    constexpr std::string_view traceSource = R"cpp(
#include "grhsim_top.hpp"

#include <iostream>

int main()
{
    GrhSIM_top sim;
    sim.init();
    sim.clock = false;
    sim.eval();
    for (unsigned cycle = 0; cycle < 60; ++cycle)
    {
        sim.clock = false;
        sim.gate_enable = cycle % 3 != 0;
        sim.write_enable = cycle % 4 != 0;
        sim.row = cycle & 1;
        sim.column = (cycle / 2) % 3;
        sim.data = cycle + 1;
        sim.eval();
        sim.clock = true;
        sim.eval();
        std::cout << sim.contents << '\n';
        sim.gate_enable = !sim.gate_enable;
        sim.eval();
        std::cout << sim.contents << '\n';
    }
}
)cpp";

    constexpr std::string_view traceMakefile = R"make(
ifeq ($(origin CXX),default)
CXX := clang++
endif
include Makefile

.PHONY: check
check: trace
	./trace > trace.log

trace: trace.cpp grhsim_top.hpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -o $@ trace.cpp $(LIB) $(LDLIBS)
)make";

    void testGate(bool constant, bool usePosedge, bool observable, bool initialized,
                  const std::filesystem::path &output = {})
    {
        Design design;
        auto &graph = design.createGraph("top");
        design.markAsTop("top");
        const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
        const LogicalType word{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
        const LogicalType memory{ValueType::Logic, 48, false, LogicDomain::TwoState, {2, 3}};
        const auto input = [&](std::string name, const LogicalType &type) {
            const auto value = graph.createValue(type);
            graph.bindInputPort(name, value);
            return value;
        };
        const auto expression = [&](OperationKind kind, const LogicalType &type,
                                    std::initializer_list<ValueId> operands) {
            const auto operation = graph.createTemporaryOperation(kind);
            for (const auto value : operands) graph.addOperand(operation, value);
            const auto result = graph.createTemporaryValue(type);
            graph.addResult(operation, result);
            return result;
        };
        const auto root = input("clock", bit);
        const auto condition = input("write_enable", bit);
        const auto first = input("row", bit);
        const auto second = input("column", {ValueType::Logic, 2, false, LogicDomain::TwoState, {}});
        const auto data = input("data", word);
        const auto low = expression(grh::op::logicNot, bit, {root});
        const auto one = expression(grh::op::constant, bit, {});
        graph.setAttr(graph.valueDef(one), "constValue", std::string("1'b1"));
        const auto d = constant ? one : input("gate_enable", bit);
        const auto latch = graph.createOperation(grh::op::latch, graph.internSymbol("gate"));
        grh::setStateLogicalType(graph, latch, bit);
        if (initialized) grh::setStateInitSpec(graph, latch, {{grh::InitKind::Constant, "1'b1"}});
        const auto latchWrite = graph.createTemporaryOperation(grh::op::latchWritePort);
        graph.setAttr(latchWrite, "latchSymbol", std::string("gate"));
        graph.setAttr(latchWrite, "writerOrder", int64_t{0});
        for (auto operand : {low, d, one}) graph.addOperand(latchWrite, operand);
        const auto q = expression(grh::op::latchReadPort, bit, {});
        graph.setAttr(graph.valueDef(q), "latchSymbol", std::string("gate"));
        const auto transparentData = constant ? expression(grh::op::constant, bit, {}) : d;
        if (constant) graph.setAttr(graph.valueDef(transparentData), "constValue", std::string("1'b1"));
        const auto transparent = expression(grh::op::mux, bit, {low, transparentData, q});
        const auto event = expression(grh::op::bitAnd, bit, {root, transparent});
        if (observable) graph.bindOutputPort("gated_clock", event);
        const auto declaration = graph.createOperation(grh::op::registerDecl, graph.internSymbol("data_store"));
        grh::setStateLogicalType(graph, declaration, memory);
        const auto write = graph.createTemporaryOperation(grh::op::registerWriteArrayPort);
        graph.setAttr(write, "regSymbol", std::string("data_store"));
        graph.setAttr(write, "writerOrder", int64_t{0x100000000});
        graph.setAttr(write, "eventEdge", std::vector<std::string>{usePosedge ? "posedge" : "negedge"});
        for (auto operand : {condition, first, second, data, event}) graph.addOperand(write, operand);
        const auto contents = expression(grh::op::registerReadPort, memory, {});
        graph.setAttr(graph.valueDef(contents), "regSymbol", std::string("data_store"));
        graph.bindOutputPort("contents", contents);

        if (!output.empty())
        {
            // The schedule compacts the graph, so clone the fixture for the baseline.
            Design baseline = design.clone();
            emitFixture(baseline, output / "reference");
        }

        PassManager manager;
        manager.addPass(std::make_unique<GrhVerifyPass>());
        manager.addPass(std::make_unique<ClockGateFoldPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success)
            for (const auto &diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
        check(result.success, "clock fold or its GRH verification failed");
        const auto operands = graph.opOperands(write);
        if (!usePosedge || observable || initialized)
        {
            check(!result.changed && graph.findOperation("gate").valid() && operands.back() == event,
                  "unsupported gate must retain its latch and event");
            return;
        }
        check(result.changed && !graph.findOperation("gate").valid() && operands.back() == root,
              "clock fold did not replace the gated event with the original clock");
        check(operands.size() == 5 && operands[1] == first && operands[2] == second && operands[3] == data &&
              grh::firstEventOperandIndex(graph, write) == 4,
              "clock fold changed the array writer payload");
        const auto writerOrder = graph.opAttrRange(write).find("writerOrder");
        check(writerOrder && writerOrder->value().get<int64_t>() == INT64_C(0x100000000),
              "clock fold changed writer order");
        if (constant)
        {
            check(operands.front() == condition, "always-on gate must retain the original write enable");
        }
        else
        {
            const auto guard = graph.valueDef(operands.front());
            const auto inputs = graph.opOperands(guard);
            check(graph.opKind(guard) == grh::op::bitAnd && inputs.size() == 2 &&
                  inputs[0] == condition && inputs[1] == d &&
                  graph.valueDomain(operands.front()) == LogicDomain::TwoState,
                  "variable gate must guard the original write enable in its original domain");
        }
        if (!output.empty()) emitFixture(design, output / "folded");
    }

    void testSimulation()
    {
        const auto output = std::filesystem::path(WOLV_CLOCK_GATE_ARTIFACT_DIR) / "clock_gate";
        testGate(false, true, false, false, output);
        const auto run = [&](const std::filesystem::path &model) {
            std::ofstream(model / "trace.cpp") << traceSource;
            std::ofstream(model / "Trace.mk") << traceMakefile;
            std::string path;
            for (char c : model.string()) path += c == '\'' ? "'\\''" : std::string(1, c);
            const auto cmd = "make --no-print-directory -C '" + path + "' -f Trace.mk check";
            check(std::system(cmd.c_str()) == 0, "clock gate simulation failed");
            std::ifstream stream(model / "trace.log");
            return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        };
        const auto reference = run(output / "reference");
        const auto folded = run(output / "folded");
        check(!reference.empty() && reference == folded, "pre- and post-fold simulation traces differ");
    }

    void testReplication(bool lateEnable)
    {
        Design design;
        auto &graph = design.createGraph("top");
        design.markAsTop("top");
        const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
        const auto input = [&](const char *name) {
            const auto result = graph.createValue(bit);
            graph.bindInputPort(name, result);
            return result;
        };
        const auto expression = [&](OperationKind kind, std::initializer_list<ValueId> operands) {
            const auto op = graph.createTemporaryOperation(kind);
            for (const auto value : operands) graph.addOperand(op, value);
            const auto result = graph.createTemporaryValue(bit);
            graph.addResult(op, result);
            return result;
        };
        const auto root = input("clock");
        const auto data = input("data");
        const auto one = expression(grh::op::constant, {});
        graph.setAttr(graph.valueDef(one), "constValue", std::string("1'b1"));
        const auto reg = [&](const char *name, ValueId clock, ValueId input, const char *edge) {
            const auto declaration = graph.createOperation(grh::op::registerDecl, graph.internSymbol(name));
            grh::setStateLogicalType(graph, declaration, bit);
            const auto write = graph.createTemporaryOperation(grh::op::registerWritePort);
            graph.setAttr(write, "regSymbol", std::string(name));
            graph.setAttr(write, "writerOrder", int64_t{0});
            graph.setAttr(write, "eventEdge", std::vector<std::string>{edge});
            for (auto operand : {one, input, clock}) graph.addOperand(write, operand);
            const auto read = expression(grh::op::registerReadPort, {});
            graph.setAttr(graph.valueDef(read), "regSymbol", std::string(name));
            return read;
        };
        const auto enable = reg("enable", root, data, lateEnable ? "negedge" : "posedge");
        const auto latch = [&](const char *name, ValueId clock) {
            const auto declaration = graph.createOperation(grh::op::latch, graph.internSymbol(name));
            grh::setStateLogicalType(graph, declaration, bit);
            grh::setStateInitSpec(graph, declaration, {{grh::InitKind::Constant, "1'b0"}});
            const auto low = expression(grh::op::bitNot, {clock});
            const auto write = graph.createTemporaryOperation(grh::op::latchWritePort);
            graph.setAttr(write, "latchSymbol", std::string(name));
            graph.setAttr(write, "writerOrder", int64_t{0});
            for (auto operand : {low, enable, one}) graph.addOperand(write, operand);
            const auto read = expression(grh::op::latchReadPort, {});
            graph.setAttr(graph.valueDef(read), "latchSymbol", std::string(name));
            return expression(grh::op::bitAnd, {clock, read});
        };
        const auto outer = latch("outer", root);
        const auto inner = latch("inner", outer);
        graph.bindOutputPort("result", reg("payload", inner, data, "posedge"));

        SessionStore session;
        session.emplace("top.repcut.replay_assignment", std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(
            RepcutReplayAssignment{{0, 0, 1, 2, 2}}));
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<GrhVerifyPass>());
        manager.addPass(std::make_unique<RepcutPass>(RepcutOptions{
            .path = "top",
            .partitionCount = 3,
            .partitioner = "assignment-replay",
            .fastReplayMaterializeOnly = true,
            .replicateClockGateLatches = true,
        }));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success)
            for (const auto &diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
        check(result.success && result.changed, "clock latch replication replay failed");
        const auto *partOne = design.findGraph("top_repcut_part1");
        const auto *partTwo = design.findGraph("top_repcut_part2");
        check(partOne && partTwo, "replay omitted a clock latch partition");
        check(partTwo->findOperation("outer").valid() == !lateEnable &&
              partTwo->findOperation("inner").valid() == !lateEnable &&
              partOne->outputPorts().empty() == !lateEnable,
              "clock latch eligibility or cascaded propagation differed");
        if (!lateEnable)
        {
            for (const auto symbol : {"outer", "inner"})
            {
                const auto init = grh::explicitStateInitSpec(*partTwo, partTwo->findOperation(symbol));
                check(init.size() == 1 && init[0].value == "1'b0", "replicated latch lost initialization");
            }
        }
    }
}

int main()
{
    try
    {
        testGate(true, true, false, false);
        testGate(false, true, false, false);
        testGate(false, false, false, false);
        testGate(false, true, true, false);
        testGate(false, true, false, true);
        testReplication(false);
        testReplication(true);
        testSimulation();
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "[clock-gate-fold] " << error.what() << '\n';
        return 1;
    }
}
