#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/builders.hpp"
#include "transform/pass_factory.hpp"
#include "transform/verify.hpp"
#include "core/transform.hpp"
#include "transform/accumulate_sink.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;
namespace ops = wolvrix::lib::dialect::grh::op;
namespace grh = wolvrix::lib::dialect::grh;
using wolvrix::lib::core::Graph;
using wolvrix::lib::core::OperationId;
using wolvrix::lib::core::OperationKind;
using wolvrix::lib::core::ValueId;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[accumulate-sink-tests] " << message << '\n';
        return 1;
    }

    ValueId makeValue(Graph &graph, const std::string &name, int32_t width)
    {
        return graph.createValue(graph.internSymbol(name), width, false);
    }

    ValueId makeInput(Graph &graph, const std::string &name, int32_t width)
    {
        const ValueId value = makeValue(graph, name, width);
        graph.bindInputPort(name, value);
        return value;
    }

    ValueId makeConst(Graph &graph, const std::string &name, int32_t width, const std::string &literal)
    {
        const ValueId value = makeValue(graph, name, width);
        const OperationId op = graph.createOperation(ops::constant, graph.internSymbol(name + "_op"));
        graph.addResult(op, value);
        graph.setAttr(op, "constValue", literal);
        return value;
    }

    ValueId makeOp(Graph &graph,
                   OperationKind kind,
                   const std::string &name,
                   int32_t width,
                   std::vector<ValueId> operands)
    {
        const ValueId value = makeValue(graph, name, width);
        const OperationId op = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        for (ValueId operand : operands)
        {
            graph.addOperand(op, operand);
        }
        graph.addResult(op, value);
        return value;
    }

    ValueId makeRegister(Graph &graph, const std::string &name, int32_t width)
    {
        const OperationId reg = graph.createOperation(ops::registerDecl, graph.internSymbol(name));
        graph.setAttr(reg, "width", static_cast<int64_t>(width));
        graph.setAttr(reg, "isSigned", false);
        const ValueId value = makeValue(graph, name + "_q", width);
        const OperationId read = graph.createOperation(ops::registerReadPort,
                                                       graph.internSymbol(name + "_read"));
        graph.addResult(read, value);
        graph.setAttr(read, "regSymbol", name);
        return value;
    }

    OperationId makeWrite(Graph &graph,
                          const std::string &name,
                          ValueId cond,
                          ValueId next,
                          ValueId mask,
                          ValueId clock)
    {
        const OperationId write = graph.createOperation(ops::registerWriteMaskPort,
                                                        graph.internSymbol(name + "_write"));
        graph.addOperand(write, cond);
        graph.addOperand(write, next);
        graph.addOperand(write, mask);
        graph.addOperand(write, clock);
        graph.setAttr(write, "regSymbol", name);
        graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(write, "writerOrder", int64_t{0});
        return write;
    }

    void makeTask(Graph &graph, const std::string &name, ValueId cond, std::vector<ValueId> args, ValueId clock)
    {
        const OperationId task = graph.createOperation(ops::systemTask, graph.internSymbol(name));
        graph.addOperand(task, cond);
        for (ValueId arg : args)
        {
            graph.addOperand(task, arg);
        }
        graph.addOperand(task, clock);
        graph.setAttr(task, "name", std::string("display"));
        graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
    }

    std::size_t countKind(const Graph &graph, OperationKind kind)
    {
        std::size_t count = 0;
        for (OperationId op : graph.operations())
        {
            count += graph.opKind(op) == kind;
        }
        return count;
    }

    bool hasRegister(const Graph &graph, const std::string &name)
    {
        for (OperationId op : graph.operations())
        {
            if (graph.opKind(op) == ops::registerDecl &&
                graph.symbolText(graph.operationSymbol(op)) == name)
            {
                return true;
            }
        }
        return false;
    }

    struct Fixture
    {
        wolvrix::lib::core::Design design;
        Graph *graph = nullptr;
        ValueId clock, reset, clean, dump, count, one, zero, ones, notReset;
    };

    // `counter` follows the generated performance counter shape:
    //   counter <= !reset ? (clean ? 0 : counter + {60'h0, count}) : 0
    // and is printed, together with its next value, when `dump` is set.
    void build(Fixture &f)
    {
        Graph &graph = f.design.createGraph("top");
        f.graph = &graph;
        f.clock = makeInput(graph, "clock", 1);
        f.reset = makeInput(graph, "reset", 1);
        f.clean = makeInput(graph, "clean", 1);
        f.dump = makeInput(graph, "dump", 1);
        f.count = makeInput(graph, "count", 4);
        f.one = makeConst(graph, "one", 1, "1'b1");
        f.zero = makeConst(graph, "zero", 64, "64'h0");
        f.ones = makeConst(graph, "ones", 64, "64'hffffffffffffffff");
        f.notReset = makeOp(graph, ops::logicNot, "not_reset", 1, {f.reset});
        const ValueId pad = makeConst(graph, "pad", 60, "60'h0");
        const ValueId wide = makeOp(graph, ops::concat, "count_wide", 64, {pad, f.count});

        const ValueId counter = makeRegister(graph, "counter", 64);
        const ValueId sum = makeOp(graph, ops::add, "counter_sum", 64, {counter, wide});
        const ValueId named = makeOp(graph, ops::assign, "counter_next", 64, {sum});
        const ValueId cleared = makeOp(graph, ops::mux, "counter_cleared", 64, {f.clean, f.zero, named});
        const ValueId next = makeOp(graph, ops::mux, "counter_d", 64, {f.notReset, cleared, f.zero});
        makeWrite(graph, "counter", f.one, next, f.ones, f.clock);
        makeTask(graph, "counter_print", f.dump, {counter, named}, f.clock);
    }

    AccumulateSinkStats audit(const Graph &graph, std::vector<AccumulateSink> &sinks, std::size_t maxConeOps = 256)
    {
        AccumulateSinkOptions options;
        options.maxConeOps = maxConeOps;
        AccumulateSinkStats stats;
        sinks = findAccumulateSinks(graph, options, &stats);
        return stats;
    }

    bool runPass(wolvrix::lib::core::Design &design, AccumulateSinkOptions::Mode mode, bool &changed)
    {
        PassManager manager;
        AccumulateSinkOptions options;
        options.mode = mode;
        manager.addPass(std::make_unique<AccumulateSinkPass>(options));
        PassDiagnostics diags;
        const auto result = manager.run(design, diags);
        changed = result.changed;
        if (!result.success || diags.hasError())
        {
            for (const auto &diagnostic : diags.messages())
                std::cerr << diagnostic.message << '\n';
        }
        return result.success && !diags.hasError();
    }

} // namespace

int main()
{
    // Case 1: the counter shape is recognized; audit leaves the graph alone and
    // drop removes the register and its update logic. The task stays and
    // prints zero for it.
    {
        Fixture f;
        build(f);
        Graph &graph = *f.graph;
        // A design register that reaches an output must survive.
        const ValueId state = makeRegister(graph, "state", 64);
        const ValueId stateNext = makeOp(graph, ops::add, "state_next", 64, {state, f.ones});
        makeWrite(graph, "state", f.one, stateNext, f.ones, f.clock);
        graph.bindOutputPort("state_out", state);

        std::vector<AccumulateSink> sinks;
        const AccumulateSinkStats stats = audit(graph, sinks);
        if (stats.registers != 2 || stats.accepted != 1 || stats.escapes != 1 || sinks.size() != 1)
        {
            return fail("Expected one accepted counter and one escaping design register");
        }
        const AccumulateSink &sink = sinks.front();
        if (sink.regSymbol != "counter" || sink.width != 64 || sink.leaves.size() != 3 ||
            sink.observers.size() != 1 || sink.readOps.size() != 1 ||
            graph.symbolText(graph.valueSymbol(sink.increment)) != "count_wide" ||
            sink.updateCond != f.one)
        {
            return fail("Unexpected description of the recognized counter");
        }
        using Kind = AccumulateSinkLeaf::Kind;
        const auto &leaves = sink.leaves;
        if (leaves[0].kind != Kind::Constant || leaves[0].constant != f.zero || leaves[0].path.size() != 2 ||
            leaves[1].kind != Kind::Add || leaves[1].path.size() != 2 ||
            leaves[1].path[0] != std::make_pair(f.notReset, true) || leaves[1].path[1] != std::make_pair(f.clean, false) ||
            leaves[2].kind != Kind::Constant || leaves[2].path.size() != 1 ||
            leaves[2].path[0] != std::make_pair(f.notReset, false))
        {
            return fail("Expected clear, accumulate and reset leaves with their path conditions");
        }

        const std::size_t before = graph.operations().size();
        bool changed = true;
        if (!runPass(f.design, AccumulateSinkOptions::Mode::Audit, changed) || changed ||
            graph.operations().size() != before)
        {
            return fail("Audit mode must not change the graph");
        }
        if (!runPass(f.design, AccumulateSinkOptions::Mode::Drop, changed) || !changed)
        {
            return fail("Drop mode should change the graph");
        }
        if (hasRegister(graph, "counter") || !hasRegister(graph, "state") ||
            countKind(graph, ops::systemTask) != 1 ||
            countKind(graph, ops::registerWriteMaskPort) != 1 ||
            countKind(graph, ops::registerReadPort) != 1 ||
            countKind(graph, ops::mux) != 0 ||
            countKind(graph, ops::add) != 1 ||
            countKind(graph, ops::assign) != 0)
        {
            return fail("Drop mode left counter logic behind or removed design logic");
        }
        if (graph.findValue("counter_next").valid() || graph.findValue("counter_q").valid() ||
            !graph.findValue("count_wide").valid() || !graph.outputPortValue("state_out").valid())
        {
            return fail("Drop mode erased the wrong values");
        }
        const auto task = graph.findOperation("counter_print");
        const auto taskOperands = graph.opOperands(task);
        if (taskOperands.size() != 4 || taskOperands[0] != f.dump || taskOperands[3] != f.clock ||
            taskOperands[1] != taskOperands[2] ||
            graph.opKind(graph.valueDef(taskOperands[1])) != ops::constant ||
            graph.valueWidth(taskOperands[1]) != 64)
        {
            return fail("Expected the print task to keep its condition and event and read zero");
        }
    }

    // Case 2: an enable-guarded bin counter is an accumulator; a running
    // maximum is a sink of another shape and is left in place.
    {
        Fixture f;
        build(f);
        Graph &graph = *f.graph;
        const ValueId enable = makeInput(graph, "enable", 1);
        const ValueId step = makeConst(graph, "step", 64, "64'h1");
        const ValueId bin = makeRegister(graph, "bin", 64);
        const ValueId binSum = makeOp(graph, ops::add, "bin_sum", 64, {step, bin});
        const ValueId binNext = makeOp(graph, ops::mux, "bin_d", 64, {f.clean, f.zero, binSum});
        const ValueId binCond = makeOp(graph, ops::bitOr, "bin_cond", 1, {f.clean, enable});
        makeWrite(graph, "bin", binCond, binNext, f.ones, f.clock);

        const ValueId pad = makeConst(graph, "pad2", 60, "60'h0");
        const ValueId wide = makeOp(graph, ops::concat, "count_wide2", 64, {pad, f.count});
        const ValueId max = makeRegister(graph, "max", 64);
        const ValueId larger = makeOp(graph, ops::gt, "max_gt", 1, {wide, max});
        const ValueId maxNext = makeOp(graph, ops::mux, "max_d", 64, {larger, wide, max});
        makeWrite(graph, "max", f.one, maxNext, f.ones, f.clock);
        makeTask(graph, "stat_print", f.dump, {bin, max}, f.clock);

        std::vector<AccumulateSink> sinks;
        const AccumulateSinkStats stats = audit(graph, sinks);
        if (stats.registers != 3 || stats.accepted != 2 || stats.otherSinks != 1 || stats.escapes != 0 ||
            stats.otherShapes.size() != 1 || stats.otherShapes.front().second != 1 ||
            stats.otherShapes.front().first != "grh.mux(grh.gt(grh.concat(K,in),SELF),grh.concat(K,in),SELF)" ||
            stats.otherExamples.front() != "max")
        {
            return fail("Expected two accumulators and one sink of another shape");
        }
        bool sawBin = false;
        for (const AccumulateSink &sink : sinks)
        {
            if (sink.regSymbol == "bin")
            {
                sawBin = sink.updateCond == binCond && sink.increment == step && sink.leaves.size() == 2;
            }
        }
        if (!sawBin)
        {
            return fail("Expected the guarded bin counter with its enable and unit increment");
        }
        bool changed = false;
        if (!runPass(f.design, AccumulateSinkOptions::Mode::Drop, changed) || !changed)
        {
            return fail("Drop mode should remove the two accumulators");
        }
        if (hasRegister(graph, "counter") || hasRegister(graph, "bin") || !hasRegister(graph, "max") ||
            countKind(graph, ops::systemTask) != 2 ||
            countKind(graph, ops::registerWriteMaskPort) != 1)
        {
            return fail("Expected only the non-accumulator sink to remain");
        }
        const auto statOperands = graph.opOperands(graph.findOperation("stat_print"));
        if (statOperands.size() != 4 || statOperands[2] != max ||
            graph.opKind(graph.valueDef(statOperands[1])) != ops::constant)
        {
            return fail("Expected the shared task to keep the surviving register and zero the dropped one");
        }
    }

    // Case 2b: a hold arm inside the clear mux is the write-enable form before
    // simplification: held <= clean ? 0 : (enable ? held + 1 : held).
    {
        Fixture f;
        build(f);
        Graph &graph = *f.graph;
        const ValueId enable = makeInput(graph, "enable", 1);
        const ValueId step = makeConst(graph, "step", 64, "64'h1");
        const ValueId held = makeRegister(graph, "held", 64);
        const ValueId heldSum = makeOp(graph, ops::add, "held_sum", 64, {held, step});
        const ValueId heldStep = makeOp(graph, ops::mux, "held_step", 64, {enable, heldSum, held});
        const ValueId heldNext = makeOp(graph, ops::mux, "held_d", 64, {f.clean, f.zero, heldStep});
        makeWrite(graph, "held", f.one, heldNext, f.ones, f.clock);
        makeTask(graph, "held_print", f.dump, {held}, f.clock);

        std::vector<AccumulateSink> sinks;
        const AccumulateSinkStats stats = audit(graph, sinks);
        const AccumulateSink *found = nullptr;
        for (const AccumulateSink &sink : sinks)
        {
            if (sink.regSymbol == "held")
            {
                found = &sink;
            }
        }
        using Kind = AccumulateSinkLeaf::Kind;
        if (stats.accepted != 2 || !found || found->leaves.size() != 3 || found->increment != step ||
            found->leaves[0].kind != Kind::Constant ||
            found->leaves[1].kind != Kind::Add || found->leaves[1].path.size() != 2 ||
            found->leaves[1].path[1] != std::make_pair(enable, true) ||
            found->leaves[2].kind != Kind::Hold || found->leaves[2].constant.valid() ||
            found->leaves[2].path[1] != std::make_pair(enable, false))
        {
            return fail("Expected the hold-arm counter with clear, accumulate and hold leaves");
        }
    }

    // Case 2c: the histogram bin shape before lane packing. The accumulate arm
    // is the outer mux and both remaining leaves are constants:
    //   if (clear || hit) bin <= hit ? bin + 1 : (clean ? 0 : 0)
    {
        Fixture f;
        build(f);
        Graph &graph = *f.graph;
        const ValueId hit = makeInput(graph, "hit", 1);
        const ValueId step = makeConst(graph, "step", 64, "64'h1");
        const ValueId zeroB = makeConst(graph, "zero_b", 64, "64'h0");
        const ValueId hist = makeRegister(graph, "hist", 64);
        const ValueId histSum = makeOp(graph, ops::add, "hist_sum", 64, {hist, step});
        const ValueId histClear = makeOp(graph, ops::mux, "hist_clear", 64, {f.clean, f.zero, zeroB});
        const ValueId histNext = makeOp(graph, ops::mux, "hist_d", 64, {hit, histSum, histClear});
        const ValueId histCond = makeOp(graph, ops::logicOr, "hist_cond", 1, {f.reset, hit});
        makeWrite(graph, "hist", histCond, histNext, f.ones, f.clock);
        makeTask(graph, "hist_print", f.dump, {hist}, f.clock);

        std::vector<AccumulateSink> sinks;
        const AccumulateSinkStats stats = audit(graph, sinks);
        const AccumulateSink *found = nullptr;
        for (const AccumulateSink &sink : sinks)
        {
            if (sink.regSymbol == "hist")
            {
                found = &sink;
            }
        }
        using Kind = AccumulateSinkLeaf::Kind;
        if (stats.accepted != 2 || !found || found->leaves.size() != 3 || found->updateCond != histCond ||
            found->leaves[0].kind != Kind::Add || found->leaves[0].path.size() != 1 ||
            found->leaves[0].path[0] != std::make_pair(hit, true) ||
            found->leaves[1].kind != Kind::Constant || found->leaves[1].constant != f.zero ||
            found->leaves[2].kind != Kind::Constant || found->leaves[2].constant != zeroB)
        {
            return fail("Expected the histogram bin with an outer accumulate arm and two constant leaves");
        }
        bool changed = false;
        if (!runPass(f.design, AccumulateSinkOptions::Mode::Drop, changed) || !changed ||
            hasRegister(graph, "hist") || hasRegister(graph, "counter"))
        {
            return fail("Drop mode should remove the histogram bin");
        }
    }

    // Case 2d: a counter that also decides whether a task runs is reported
    // but kept, because the task condition must stay live.
    {
        Fixture f;
        build(f);
        Graph &graph = *f.graph;
        const ValueId step = makeConst(graph, "step", 64, "64'h1");
        const ValueId limit = makeConst(graph, "limit", 64, "64'h64");
        const ValueId idle = makeRegister(graph, "idle", 64);
        const ValueId idleSum = makeOp(graph, ops::add, "idle_sum", 64, {idle, step});
        const ValueId idleNext = makeOp(graph, ops::mux, "idle_d", 64, {f.clean, f.zero, idleSum});
        makeWrite(graph, "idle", f.one, idleNext, f.ones, f.clock);
        const ValueId stuck = makeOp(graph, ops::gt, "idle_stuck", 1, {idle, limit});
        makeTask(graph, "idle_error", stuck, {}, f.clock);

        std::vector<AccumulateSink> sinks;
        const AccumulateSinkStats stats = audit(graph, sinks);
        bool flagged = false;
        for (const AccumulateSink &sink : sinks)
        {
            flagged = flagged || (sink.regSymbol == "idle" && sink.observesCondition);
        }
        bool changed = false;
        if (stats.accepted != 2 || stats.conditionObservers != 1 || !flagged ||
            !runPass(f.design, AccumulateSinkOptions::Mode::Drop, changed) || !changed ||
            !hasRegister(graph, "idle") || hasRegister(graph, "counter") ||
            graph.opOperands(graph.findOperation("idle_error"))[0] != stuck)
        {
            return fail("Expected the condition-observing counter to be reported and kept");
        }
    }

    // Case 3: shapes that must not be recognized.
    {
        Fixture f;
        build(f);
        Graph &graph = *f.graph;
        const ValueId step = makeConst(graph, "step", 64, "64'h1");
        const ValueId partial = makeConst(graph, "partial", 64, "64'h00000000ffffffff");

        // Two write ports.
        const ValueId twice = makeRegister(graph, "twice", 64);
        const ValueId twiceSum = makeOp(graph, ops::add, "twice_sum", 64, {twice, step});
        makeWrite(graph, "twice", f.one, twiceSum, f.ones, f.clock);
        const OperationId second = graph.createOperation(ops::registerWriteMaskPort,
                                                         graph.internSymbol("twice_write_b"));
        graph.addOperand(second, f.clean);
        graph.addOperand(second, f.zero);
        graph.addOperand(second, f.ones);
        graph.addOperand(second, f.clock);
        graph.setAttr(second, "regSymbol", std::string("twice"));
        graph.setAttr(second, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(second, "writerOrder", int64_t{1});

        // A partial write mask.
        const ValueId masked = makeRegister(graph, "masked", 64);
        const ValueId maskedSum = makeOp(graph, ops::add, "masked_sum", 64, {masked, step});
        makeWrite(graph, "masked", f.one, maskedSum, partial, f.clock);

        // The increment depends on the register itself.
        const ValueId doubled = makeRegister(graph, "doubled", 64);
        const ValueId half = makeOp(graph, ops::lShr, "doubled_half", 64, {doubled, step});
        const ValueId doubledSum = makeOp(graph, ops::add, "doubled_sum", 64, {doubled, half});
        makeWrite(graph, "doubled", f.one, doubledSum, f.ones, f.clock);

        // The value feeds another register.
        const ValueId feeder = makeRegister(graph, "feeder", 64);
        const ValueId feederSum = makeOp(graph, ops::add, "feeder_sum", 64, {feeder, step});
        makeWrite(graph, "feeder", f.one, feederSum, f.ones, f.clock);
        const ValueId copy = makeRegister(graph, "copy", 64);
        makeWrite(graph, "copy", f.one, feeder, f.ones, f.clock);
        graph.bindOutputPort("copy_out", copy);

        std::vector<AccumulateSink> sinks;
        const AccumulateSinkStats stats = audit(graph, sinks);
        if (sinks.size() != 1 || sinks.front().regSymbol != "counter" || stats.registers != 6 ||
            stats.writePorts != 1 || stats.writeShape != 1 || stats.selfDependent != 1 || stats.escapes != 2)
        {
            return fail("Expected every non-accumulator shape to be rejected for its own reason");
        }
        const AccumulateSinkStats limited = audit(graph, sinks, 1);
        if (!sinks.empty() || limited.coneLimit == 0)
        {
            return fail("Expected the cone limit to reject the counter");
        }
    }

    // Case 7: bank mode turns the write port into an accumulate port.
    //   before: write(1, !reset ? (clean ? 0 : counter + wide) : 0, ones, clock)
    //   after:  write(clear, increment, ones, clock) with accumulate=true,
    //           accumulateClear="64'h0", clear = !(!reset & !clean) and
    //           increment = assign(wide), a value of its own.
    // The sum and its named copy stay for the task and are marked on-demand;
    // the two muxes are gone.
    {
        Fixture f;
        build(f);
        Graph &graph = *f.graph;
        bool changed = false;
        if (!runPass(f.design, AccumulateSinkOptions::Mode::Bank, changed) || !changed)
        {
            return fail("Bank mode should change the graph");
        }
        OperationId write, sum, named, task;
        for (OperationId op : graph.operations())
        {
            const std::string name(graph.symbolText(graph.operationSymbol(op)));
            if (graph.opKind(op) == ops::registerWriteMaskPort)
            {
                write = op;
            }
            else if (name == "counter_sum_op")
            {
                sum = op;
            }
            else if (name == "counter_next_op")
            {
                named = op;
            }
            else if (name == "counter_print")
            {
                task = op;
            }
        }
        if (!write.valid() || !sum.valid() || !named.valid() || !task.valid() ||
            countKind(graph, ops::mux) != 0 || countKind(graph, ops::registerWriteMaskPort) != 1)
        {
            return fail("Bank mode should keep the port, the sum and its copy, and drop the muxes");
        }
        const auto boolAttr = [&](OperationId op, std::string_view key) {
            const auto attr = graph.getOperation(op).attr(key);
            const bool *value = attr ? std::get_if<bool>(&*attr) : nullptr;
            return value != nullptr && *value;
        };
        const auto clearAttr = graph.getOperation(write).attr(kAccumulateClearAttr);
        const std::string *clearLiteral = clearAttr ? std::get_if<std::string>(&*clearAttr) : nullptr;
        const auto operands = graph.opOperands(write);
        if (!boolAttr(write, kAccumulateAttr) || clearLiteral == nullptr || *clearLiteral != "64'h0" ||
            operands.size() != 4 || operands[2] != f.ones || operands[3] != f.clock)
        {
            return fail("Expected an accumulate port that clears to the reset constant");
        }
        const OperationId incrementDef = graph.valueDef(operands[1]);
        const OperationId clearDef = graph.valueDef(operands[0]);
        if (!incrementDef.valid() || graph.opKind(incrementDef) != ops::assign ||
            graph.valueWidth(operands[1]) != 64 || graph.getValue(operands[1]).users().size() != 1 ||
            graph.symbolText(graph.valueSymbol(graph.opOperands(incrementDef)[0])) != "count_wide")
        {
            return fail("Expected an ungated increment value owned by the port");
        }
        // clear = !(!reset & !clean): the register never holds.
        if (!clearDef.valid() || graph.opKind(clearDef) != ops::bitNot || graph.valueWidth(operands[0]) != 1 ||
            graph.opKind(graph.valueDef(graph.opOperands(clearDef)[0])) != ops::bitAnd)
        {
            return fail("Expected the clear condition to be the complement of the accumulate path");
        }
        if (!boolAttr(sum, kAccumulateDemandAttr) || !boolAttr(named, kAccumulateDemandAttr) ||
            graph.opOperands(task).size() != 4)
        {
            return fail("Expected the printed sum to be marked for on-demand evaluation");
        }
    }

    // Case 8: a counter that can hold gets a gated increment, and one that
    // is narrower than the bank word stays an ordinary register.
    {
        Fixture f;
        build(f);
        Graph &graph = *f.graph;
        const ValueId enable = makeInput(graph, "enable", 1);
        const ValueId step = makeConst(graph, "step", 64, "64'h1");
        const ValueId held = makeRegister(graph, "held", 64);
        const ValueId heldSum = makeOp(graph, ops::add, "held_sum", 64, {held, step});
        const ValueId heldKept = makeOp(graph, ops::mux, "held_kept", 64, {enable, heldSum, held});
        const ValueId heldNext = makeOp(graph, ops::mux, "held_d", 64, {f.reset, f.zero, heldKept});
        makeWrite(graph, "held", f.one, heldNext, f.ones, f.clock);
        const ValueId narrowOnes = makeConst(graph, "narrow_ones", 20, "20'hfffff");
        const ValueId narrowStep = makeConst(graph, "narrow_step", 20, "20'h1");
        const ValueId narrow = makeRegister(graph, "narrow", 20);
        const ValueId narrowSum = makeOp(graph, ops::add, "narrow_sum", 20, {narrow, narrowStep});
        const OperationId narrowWrite = makeWrite(graph, "narrow", f.one, narrowSum, narrowOnes, f.clock);
        makeTask(graph, "extra_print", f.dump, {held, narrow}, f.clock);

        bool changed = false;
        if (!runPass(f.design, AccumulateSinkOptions::Mode::Bank, changed) || !changed)
        {
            return fail("Bank mode should rewrite the wide counters");
        }
        std::size_t accumulatePorts = 0;
        bool heldGated = false;
        for (OperationId op : graph.operations())
        {
            if (graph.opKind(op) != ops::registerWriteMaskPort)
            {
                continue;
            }
            const auto attr = graph.getOperation(op).attr(kAccumulateAttr);
            const bool *accumulate = attr ? std::get_if<bool>(&*attr) : nullptr;
            if (accumulate == nullptr || !*accumulate)
            {
                continue;
            }
            ++accumulatePorts;
            const auto symbol = graph.getOperation(op).attr("regSymbol");
            if (symbol && std::get<std::string>(*symbol) == "held")
            {
                // increment = (!reset & enable) ? step : 0, clear = reset
                const OperationId def = graph.valueDef(graph.opOperands(op)[1]);
                heldGated = graph.opKind(def) == ops::mux && graph.opOperands(def)[1] == step &&
                            graph.opOperands(op)[0] == f.reset;
            }
        }
        const auto narrowAttr = graph.getOperation(narrowWrite).attr(kAccumulateAttr);
        if (accumulatePorts != 2 || !heldGated || narrowAttr || graph.opOperands(narrowWrite)[1] != narrowSum)
        {
            return fail("Expected a gated increment for the holding counter and an untouched narrow counter");
        }
    }

    // Register storage and task observers must both support bank emission.
    auto staysOrdinary = [](std::string_view op, std::string_view attr,
                            wolvrix::lib::core::AttributeValue value) {
        Fixture f;
        build(f);
        f.graph->setAttr(f.graph->findOperation(op), attr, std::move(value));
        bool changed = false;
        return runPass(f.design, AccumulateSinkOptions::Mode::Bank, changed) && !changed;
    };
    if (!staysOrdinary("counter", "isSigned", true) ||
        !staysOrdinary("counter", "regToMem.intent.group", std::string("rows")) ||
        !staysOrdinary("counter_print", "procKind", std::string("final")))
    {
        return fail("Expected signed or intent-backed state and final task counters to stay ordinary");
    }

    // The new IR uses separate masked/unmasked writers and explicit ordering.
    // Bank the unmasked writer on the selected graph, retaining its layout,
    // initialization and event. A graph outside the selected path must be untouched.
    {
        Fixture f;
        build(f);
        auto &graph = *f.graph;
        auto &unrelated = f.design.createGraph("unrelated");
        const auto unrelatedValue = makeConst(unrelated, "untouched", 1, "1'b0");
        const auto write = graph.findOperation("counter_write");
        const auto declaration = graph.findOperation("counter");
        graph.eraseOperand(write, 2);
        graph.setOpKind(write, ops::registerWritePort);
        graph.setAttr(write, "writerOrder", int64_t{17});
        const grh::InitSpec init{{grh::InitKind::Constant, "64'h1234"}};
        grh::setStateInitSpec(graph, declaration, init);

        std::string error;
        const std::array<std::string_view, 2> options{"-mode=bank", "-path=top"};
        auto pass = makePass("accumulate-sink", options, error);
        if (!pass)
            return fail(error);
        PassManager manager;
        manager.addPass(std::move(pass));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diags;
        const auto result = manager.run(f.design, diags);
        if (!result.success || !result.changed)
        {
            for (const auto &diagnostic : diags.messages())
                std::cerr << diagnostic.message << '\n';
            return fail("Expected an unmasked accumulate write to pass grh.verify");
        }
        const auto banked = graph.getOperation(write).attr(kAccumulateAttr);
        const auto order = graph.getOperation(write).attr("writerOrder");
        const auto operands = graph.opOperands(write);
        if (graph.opKind(write) != ops::registerWritePort || !banked || !std::get<bool>(*banked) ||
            !order || std::get<int64_t>(*order) != 17 || operands.size() != 3 || operands[2] != f.clock ||
            grh::stateInitSpec(graph, declaration) != init || unrelated.findValue("untouched") != unrelatedValue)
        {
            return fail("Bank changed writer metadata, state initialization, or a graph outside -path");
        }
        bool changed = true;
        if (!runPass(f.design, AccumulateSinkOptions::Mode::Bank, changed) || changed)
            return fail("An already banked writer was rewritten on retry");
    }
    return 0;
}
