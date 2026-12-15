#include "dialect/grh/ops.hpp"

#include "core/attributes.hpp"
#include "core/wolvrix.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "dialect/grh/builders.hpp"
#include "core/transform.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/node_evolution.hpp"
#include "transform/split_static_array.hpp"
#include "transform/verify.hpp"

#include "../../lib/transform/logic_eval.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;

namespace
{
    int fail(const std::string &message)
    {
        std::cerr << "[split-static-array-tests] " << message << '\n';
        return 1;
    }

    std::string contents(const std::filesystem::path &path)
    {
        std::ifstream input(path);
        return {(std::istreambuf_iterator<char>(input)), {}};
    }

    ValueId constant(Graph &graph, const std::string &name, int32_t width, const std::string &literal)
    {
        const ValueId value = graph.createValue(graph.internSymbol(name), width, false);
        const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                     graph.internSymbol(name + "_op"));
        graph.setAttr(op, "constValue", literal);
        graph.addResult(op, value);
        return value;
    }

    ValueId unary(Graph &graph, OperationKind kind, const std::string &name, ValueId operand,
                  std::span<const int64_t> shape = {})
    {
        const ValueId value = graph.createValue(graph.internSymbol(name), graph.valueWidth(operand),
                                                graph.valueSigned(operand), graph.valueType(operand), shape,
                                                graph.valueDomain(operand));
        const OperationId op = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        graph.addOperand(op, operand);
        graph.addResult(op, value);
        return value;
    }

    ValueId arrayCreate(Graph &graph, const std::string &name, std::span<const ValueId> elements,
                        std::span<const int64_t> suffixShape = {})
    {
        std::vector<int64_t> shape{static_cast<int64_t>(elements.size())};
        shape.insert(shape.end(), suffixShape.begin(), suffixShape.end());
        int64_t width = 0;
        for (const ValueId element : elements) width += graph.valueWidth(element);
        const ValueId value = graph.createValue(graph.internSymbol(name), static_cast<int32_t>(width),
                                                graph.valueSigned(elements.front()), ValueType::Logic, shape,
                                                graph.valueDomain(elements.front()));
        const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::arrayCreate,
                                                     graph.internSymbol(name + "_op"));
        for (const ValueId element : elements) graph.addOperand(op, element);
        graph.addResult(op, value);
        return value;
    }

    ValueId readElement(Graph &graph, const std::string &name, ValueId base,
                        std::span<const ValueId> indices, std::span<const int64_t> resultShape = {})
    {
        int64_t elementCount = 1;
        for (const int64_t dim : graph.valueShape(base)) elementCount *= dim;
        int32_t width = graph.valueWidth(base) / static_cast<int32_t>(elementCount);
        for (std::size_t i = indices.size(); i < graph.valueShape(base).size(); ++i)
            width *= static_cast<int32_t>(graph.valueShape(base)[i]);
        const ValueId result = graph.createValue(graph.internSymbol(name), width,
                                                 graph.valueSigned(base), graph.valueType(base), resultShape,
                                                 graph.valueDomain(base));
        const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray,
                                                     graph.internSymbol(name + "_op"));
        graph.addOperand(op, base);
        for (const ValueId index : indices) graph.addOperand(op, index);
        graph.addResult(op, result);
        graph.bindOutputPort(name, result);
        return result;
    }

    OperationId makeState(Graph &graph, const std::string &name, const LogicalType &type, ::wolvrix::lib::dialect::grh::InitStep init)
    {
        const OperationId state = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(name));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, state, type);
        ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, state, {std::move(init)});
        return state;
    }

    ValueId readState(Graph &graph, const std::string &name, const std::string &target,
                      const LogicalType &resultType, std::span<const ValueId> indices = {}, bool output = true)
    {
        const ValueId result = graph.createValue(graph.internSymbol(name), resultType);
        const OperationId read = graph.createOperation(indices.empty() ? ::wolvrix::lib::dialect::grh::op::registerReadPort
                                                                      : ::wolvrix::lib::dialect::grh::op::registerReadArrayPort,
                                                       graph.internSymbol(name + "_op"));
        for (const ValueId index : indices) graph.addOperand(read, index);
        graph.addResult(read, result);
        graph.setAttr(read, "regSymbol", target);
        if (output) graph.bindOutputPort(name, result);
        return result;
    }

    OperationId writeState(Graph &graph, const std::string &name, const std::string &target,
                           OperationKind kind, std::span<const ValueId> operands, int64_t order)
    {
        const OperationId write = graph.createOperation(kind, graph.internSymbol(name));
        for (const ValueId operand : operands) graph.addOperand(write, operand);
        graph.setAttr(write, "regSymbol", target);
        graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(write, "writerOrder", order);
        return write;
    }

    ValueId staticSlice(Graph &graph, const std::string &name, ValueId base, int64_t start, int64_t width,
                        bool output = false)
    {
        const ValueId result = graph.createValue(graph.internSymbol(name), static_cast<int32_t>(width), false,
                                                 graph.valueType(base), std::span<const int64_t>{},
                                                 graph.valueDomain(base));
        const OperationId slice = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic,
                                                        graph.internSymbol(name + "_op"));
        graph.addOperand(slice, base);
        graph.addResult(slice, result);
        graph.setAttr(slice, "sliceStart", start);
        graph.setAttr(slice, "sliceEnd", start + width - 1);
        if (output) graph.bindOutputPort(name, result);
        return result;
    }

    bool split(Graph &graph, Design &design, std::optional<bool> keepDeclared = std::nullopt)
    {
        PassManager manager;
        manager.options().graphThreads = 2;
        manager.options().keepDeclaredSymbols = keepDeclared;
        SplitStaticArrayOptions options;
        if (const char *directory = std::getenv("WOLVRIX_NODE_EVOLUTION_TEST_DIR")) {
            static std::size_t sequence = 0;
            std::filesystem::create_directories(directory);
            options.traceNodeEvolution = (std::filesystem::path(directory) /
                (graph.symbol() + "-" + std::to_string(++sequence) + ".jsonl")).string();
        }
        manager.addPass(std::make_unique<SplitStaticArrayPass>(options));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const PassManagerResult result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !result.changed) {
            for (const auto &message : diagnostics.messages()) std::cerr << message.message << '\n';
            return false;
        }
        if (!options.traceNodeEvolution.empty())
        {
            std::ifstream trace(options.traceNodeEvolution);
            const std::string content((std::istreambuf_iterator<char>(trace)), {});
            if (content.find("\"replayComplete\":true") == std::string::npos)
            {
                std::cerr << "[split-static-array-tests] native replay has unexplained changes in "
                          << options.traceNodeEvolution << '\n';
                return false;
            }
        }
        for (const OperationId op : graph.operations())
        {
            if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::assign && graph.opOperands(op).size() == 1 &&
                graph.opResults(op).size() == 1 && graph.opOperands(op)[0] == graph.opResults(op)[0])
            {
                std::cerr << "[split-static-array-tests] self assignment produced at op " << op.index << '\n';
                return false;
            }
        }
        return true;
    }

    bool dce(Design &design, std::optional<bool> keepDeclared = std::nullopt)
    {
        PassManager manager;
        manager.options().keepDeclaredSymbols = keepDeclared;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const PassManagerResult result = manager.run(design, diagnostics);
        return result.success && !diagnostics.hasError() && result.changed;
    }

    struct ConcatFixture
    {
        Design design;
        Graph *graph = nullptr;
        ValueId array;
        ValueId read;

        ConcatFixture()
        {
            graph = &design.createGraph("g");
            const ValueId e0 = constant(*graph, "e0", 8, "8'h10");
            const ValueId e1 = constant(*graph, "e1", 8, "8'h11");
            const ValueId e2 = constant(*graph, "e2", 8, "8'h12");
            const std::array<int64_t, 1> shape{3};
            const ValueId packed = graph->createValue(graph->internSymbol("packed"), 24, false,
                                                       ValueType::Logic, shape);
            const OperationId concat = graph->createOperation(::wolvrix::lib::dialect::grh::op::concat,
                                                               graph->internSymbol("packed_op"));
            for (const ValueId element : {e2, e1, e0}) graph->addOperand(concat, element);
            graph->addResult(concat, packed);
            array = unary(*graph, ::wolvrix::lib::dialect::grh::op::assign, "array", packed, shape);
            graph->addDeclaredSymbol(graph->valueSymbol(array));
            const ValueId zero = constant(*graph, "zero", 2, "2'd0");
            read = readElement(*graph, "out", array, std::span<const ValueId>(&zero, 1));
        }
    };

    // Evaluate the rewritten read/enable cones against the actual scalar initializers.
    slang::SVInt evaluateStateValue(const Graph &graph, ValueId value,
                                    const std::unordered_map<ValueId, uint64_t, ValueIdHash> &inputs)
    {
        if (const auto found = inputs.find(value); found != inputs.end())
            return slang::SVInt(graph.valueWidth(value), found->second, graph.valueSigned(value));
        const auto op = graph.valueDef(value);
        namespace grh = wolvrix::lib::dialect::grh;
        if (graph.opKind(op) == grh::op::constant)
            return slang::SVInt::fromString(readAttribute<std::string>(graph, op, "constValue").value());
        if (graph.opKind(op) == grh::op::registerReadPort) {
            const auto target = readAttribute<std::string>(graph, op, "regSymbol").value();
            const auto init = grh::stateInitSpec(graph, graph.findOperation(target));
            return slang::SVInt::fromString(init.at(0).value);
        }
        std::vector<slang::SVInt> operands;
        for (const auto operand : graph.opOperands(op))
            operands.push_back(evaluateStateValue(graph, operand, inputs));
        const auto bits = wolvrix::lib::transform::detail::evaluateLogicOperation(graph, op, operands, graph.opKind(op));
        if (!bits) throw std::runtime_error("cannot evaluate mixed-state read or write enable");
        return *bits;
    }

    int testStaticWriteTargets(int rows, int bits, int fixedWrites, bool hasStaticRead, bool expectSplit)
    {
        namespace grh = wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("indexed_table");
        const LogicalType type{ValueType::Logic, rows * bits, false, LogicDomain::FourState, {rows}};
        const LogicalType element{ValueType::Logic, bits, false, LogicDomain::FourState, {}};
        const auto state = makeState(graph, "table", type, {grh::InitKind::Fill, std::to_string(bits) + "'d1"});
        graph.setOpSrcLoc(state, {.file = "table.fir", .line = 1, .pass = "ingest-firrtl"});
        const auto addr = graph.createValue(graph.internSymbol("addr"), 9, false);
        graph.bindInputPort("addr", addr);
        const auto selected = readState(graph, "selected", "table", element, std::array{addr});
        const auto clk = graph.createValue(graph.internSymbol("clk"), 1, false);
        graph.bindInputPort("clk", clk);
        const auto en = constant(graph, "active", 1, "1'b1");
        const auto data = constant(graph, "scalar", bits, std::to_string(bits) + "'d1");
        for (int i = 0; i < fixedWrites; ++i) {
            const auto index = constant(graph, "index_" + std::to_string(i), 9, "9'd" + std::to_string(i));
            writeState(graph, "writer_" + std::to_string(i), "table", grh::op::registerWriteArrayPort,
                       std::array{en, index, data, clk}, i + 1);
            if (hasStaticRead && i == 0)
                readState(graph, "first", "table", element, std::array{index});
        }
        if (hasStaticRead) {
            const auto full = graph.createValue(graph.internSymbol("full"), type);
            graph.bindInputPort("full", full);
            writeState(graph, "whole", "table", grh::op::registerWritePort, std::array{en, full, clk}, 0);
        }

        PassManager manager;
        SplitStaticArrayOptions options;
        options.splitMixedStateArrays = true;
        manager.addPass(std::make_unique<SplitStaticArrayPass>(options));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || result.changed != expectSplit ||
            graph.findOperation("table").valid() == expectSplit)
            return fail("unexpected eligibility of a table with static indexed writers");
        if (!expectSplit) return 0;
        if (evaluateStateValue(graph, selected, {{addr, static_cast<uint64_t>(rows - 1)}}).as<int>() != 1 ||
            evaluateStateValue(graph, selected, {{addr, static_cast<uint64_t>(rows)}}).as<int>() != 0)
            return fail("dynamic read lost the highest row or its out-of-range behavior");
        std::map<std::pair<std::string, int64_t>, OperationId> writers;
        for (auto op : graph.operations()) {
            if (!grh::isRegisterWritePortKind(graph.opKind(op))) continue;
            const auto name = readAttribute<std::string>(graph, op, "regSymbol").value();
            const auto order = readAttribute<int64_t>(graph, op, "writerOrder").value();
            const auto operands = graph.opOperands(op);
            if (graph.opKind(op) != grh::op::registerWritePort || operands.size() != 3 ||
                operands[0] != en || operands[2] != clk || (order > 0 && operands[1] != data) ||
                !writers.emplace(std::pair{name, order}, op).second)
                return fail("static indexed write changed its enable, payload, clock, or priority");
        }
        for (int row = 0; row < rows; ++row) {
            const auto name = "table_" + std::to_string(row);
            if (!graph.findOperation(name) || writers.contains({name, row + 1}) != (row < fixedWrites) ||
                writers.contains({name, 0}) != hasStaticRead)
                return fail("wrong scalar write targets for indexed and whole writes");
        }
        return 0;
    }

    int testMixedStateSplit(bool enabled, bool memory, int rows, bool firrtl = true)
    {
        namespace grh = wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("mixed");
        const LogicalType rowType{ValueType::Logic, 8, false, LogicDomain::FourState, {}};
        const auto state = makeState(graph, "r", {ValueType::Logic, rows * 8, false, LogicDomain::FourState, {rows}},
                                     rows == 3 ? grh::InitStep{grh::InitKind::Constant, "24'h563412"}
                                               : grh::InitStep{grh::InitKind::Fill, "8'h0"});
        if (firrtl) graph.setOpSrcLoc(state, {.file = "mixed.fir", .line = 1, .pass = "ingest-firrtl"});
        if (memory) graph.setAttr(state, "firrtl.memory", std::string("r"));
        const auto input = [&](const char *name, int width) {
            const auto value = graph.createValue(graph.internSymbol(name), width, false);
            graph.bindInputPort(name, value);
            return value;
        };
        const auto index = input("index", 2), narrowIndex = input("narrowIndex", 1), enable = input("enable", 1);
        const auto data = input("data", 8), mask = input("mask", 8);
        const auto clock = input("clock", 1), reset = input("reset", 1);
        const auto result = readState(graph, "selected", "r", rowType, std::array{index});
        const auto second = readState(graph, "other", "r", rowType, std::array{narrowIndex});
        std::array<ValueId, 3> staticReads;
        for (int row = 0; row < 3; ++row) {
            const auto name = "row" + std::to_string(row);
            const auto number = constant(graph, name + "_index", 2, "2'd" + std::to_string(row));
            staticReads[row] = readState(graph, name, "r", rowType, std::array{number});
        }
        const auto masked = writeState(graph, "masked", "r", grh::op::registerWriteArrayMaskPort,
                                       std::array{enable, index, data, mask, clock, reset}, 9);
        graph.setAttr(masked, "eventEdge", std::vector<std::string>{"posedge", "negedge"});
        const auto narrow = writeState(graph, "narrow", "r", grh::op::registerWriteArrayPort,
                                       std::array{enable, narrowIndex, data, clock}, 2);
        const auto staticIndex = constant(graph, "staticIndex", 2, "2'd2");
        const auto fixed = writeState(graph, "fixed", "r", grh::op::registerWriteArrayPort,
                                      std::array{enable, staticIndex, data, clock}, 4);
        if (firrtl) {
            graph.setAttr(masked, "firrtl.clockOperand", int64_t{4});
            graph.setAttr(masked, "firrtl.asyncResetOperand", int64_t{5});
            graph.setAttr(narrow, "firrtl.clockOperand", int64_t{3});
            graph.setAttr(fixed, "firrtl.clockOperand", int64_t{3});
        }
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto current = tree.addNode(tree.root(), "r"), next = tree.addNode(tree.root(), "r$NEXT");
        const auto consumer = tree.addNode(tree.root(), "selected");
        graph.setOpSemanticIds(state, {&current, 1});
        for (const auto writer : {masked, narrow, fixed}) graph.setOpSemanticIds(writer, {&next, 1});
        graph.setOpSemanticIds(graph.valueDef(result), {&consumer, 1});
        graph.setValueSemanticIds(result, {&consumer, 1});
        for (const auto &[slot, input] : std::array{std::pair{0u, enable}, std::pair{1u, index}, std::pair{3u, mask}}) {
            const auto source = tree.addNode(tree.root(), graph.valueDisplayName(input));
            graph.setValueSemanticIds(input, {&source, 1});
            graph.addSemanticBoundaryUse({source, next, input, masked, slot, "data"});
        }

        SplitStaticArrayOptions options;
        options.splitMixedStateArrays = enabled;
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>(options));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto run = manager.run(design, diagnostics);
        if (!run.success || diagnostics.hasError() || !graph.validateSemanticTree().empty()) {
            for (const auto &message : diagnostics.messages()) std::cerr << message.message << '\n';
            return fail("mixed-state split produced an invalid graph");
        }
        if (!enabled || memory || rows > 128 || !firrtl) {
            if (run.changed || !graph.findOperation("r") || !tree.contains(current) || !tree.contains(next))
                return fail("default mode, FIRRTL memory, SystemVerilog, or over-budget family was split");
            return 0;
        }
        if (!run.changed || graph.findOperation("r") || tree.contains(current) || tree.contains(next) ||
            !tree.contains(consumer) || graph.outputPortValue("selected") != result)
            return fail("mixed split lost the selected output or retained the original state family");
        if (graph.opKind(graph.valueDef(result)) != grh::op::sliceArray ||
            graph.opKind(graph.valueDef(second)) != grh::op::sliceArray ||
            graph.opOperands(graph.valueDef(result)).front() != graph.opOperands(graph.valueDef(second)).front())
            return fail("dynamic reads did not share the scalar-state view");
        const std::array<int, 4> expected{0x12, 0x34, 0x56, 0};
        for (uint64_t address = 0; address < expected.size(); ++address)
            if (evaluateStateValue(graph, result, {{index, address}}).as<int>() != expected[address])
                return fail("dynamic read returned the wrong row or out-of-range value");
        std::map<std::string, std::map<int64_t, OperationId>> writers;
        for (const auto op : graph.operations()) {
            if (grh::isRegisterReadPortKind(graph.opKind(op)) && graph.opKind(op) != grh::op::registerReadPort)
                return fail("indexed state read remains after mixed split");
            if (grh::isRegisterWritePortKind(graph.opKind(op))) {
                const auto target = readAttribute<std::string>(graph, op, "regSymbol").value();
                const auto order = readAttribute<int64_t>(graph, op, "writerOrder").value();
                if (!writers[target].emplace(order, op).second)
                    return fail("mixed split duplicated a writer on one row");
            }
        }
        for (int row = 0; row < 3; ++row) {
            const auto name = "r_" + std::to_string(row);
            if (readAttribute<std::string>(graph, graph.valueDef(staticReads[row]), "regSymbol") != name ||
                !tree.findNode(tree.root(), name) || !tree.findNode(tree.root(), "r$NEXT_" + std::to_string(row)))
                return fail("static read or SemanticTree member targets the wrong row");
            const auto &ports = writers.at(name);
            if (ports.contains(4) != (row == 2))
                return fail("static override changed priority or target");
            const auto writer = ports.at(9);
            const auto ops = graph.opOperands(writer);
            if (graph.opKind(writer) != grh::op::registerWriteMaskPort || ops.size() != 5 ||
                ops[1] != data || ops[2] != mask || ops[3] != clock || ops[4] != reset ||
                readAttribute<std::vector<std::string>>(graph, writer, "eventEdge") !=
                    std::vector<std::string>{"posedge", "negedge"} ||
                readAttribute<int64_t>(graph, writer, "firrtl.clockOperand") != 3 ||
                readAttribute<int64_t>(graph, writer, "firrtl.asyncResetOperand") != 4)
                return fail("dynamic masked write lost payload, mask, or event metadata");
            const auto guard = graph.valueDef(ops[0]);
            const auto hit = graph.valueDef(graph.opOperands(guard)[1]);
            const auto member = tree.findNode(tree.root(), "r$NEXT_" + std::to_string(row));
            for (const auto &[user, slot, input] : std::array{
                     std::tuple{guard, 0u, enable}, std::tuple{hit, 0u, index}, std::tuple{writer, 2u, mask}}) {
                const auto uses = graph.semanticBoundaryUsesForOperation(user);
                if (!std::ranges::any_of(uses, [&](const auto &use) {
                        return use.value == input && use.operandIndex == slot && use.target == member &&
                               use.source == graph.valueSemanticIds(input).front();
                    }))
                    return fail("dynamic writer boundary use lost its source, scalar target, or operand");
            }
            for (int address = 0; address < 4; ++address) {
                for (uint64_t active : {0, 1}) {
                    if (evaluateStateValue(graph, ops[0], {{index, address}, {enable, active}}).as<int>() !=
                        int(active && address == row))
                        return fail("dynamic writer guard selected an incorrect row or ignored its enable");
                }
            }
            if (row == 2 && !ports.contains(2)) continue;
            const auto lo = ports.at(2);
            if (graph.opKind(lo) != grh::op::registerWritePort || graph.opOperands(lo).size() != 3 ||
                graph.opOperands(lo)[1] != data || graph.opOperands(lo)[2] != clock)
                return fail("narrow index writer lost its payload or clock");
            for (int address = 0; address < 2; ++address)
                if (evaluateStateValue(graph, graph.opOperands(lo)[0], {{narrowIndex, address}, {enable, 1}}).as<int>() !=
                    int(address == row))
                    return fail("narrow index aliased an unrepresentable row");
        }
        return 0;
    }
}

int main()
{
    if (testStaticWriteTargets(6, 7, 6, false, true) || testStaticWriteTargets(8, 9, 8, false, false) ||
        testStaticWriteTargets(160, 2, 160, true, true) || testStaticWriteTargets(160, 2, 1, true, false) ||
        testStaticWriteTargets(257, 2, 257, true, false))
        return 1;
    if (testMixedStateSplit(false, false, 3) || testMixedStateSplit(true, false, 3) ||
        testMixedStateSplit(true, true, 3) || testMixedStateSplit(true, false, 129) ||
        testMixedStateSplit(true, false, 3, false))
        return 1;
    // Each execution entry replaces one aggregate object with all sibling
    // members, including the member that has no static consumer.
    for (int entry = 0; entry < 3; ++entry) {
        Design design;
        auto &graph = design.createGraph("semantic_array");
        const auto a = constant(graph, "a", 8, "8'h12");
        const auto b = constant(graph, "b", 8, "8'h34");
        const auto array = arrayCreate(graph, "array", std::array<ValueId, 2>{a, b});
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_array");
        const auto node = tree.addNode(tree.root(), "array");
        graph.setOpSemanticIds(graph.valueDef(array), std::span<const SemanticId>(&node, 1));
        graph.setValueSemanticIds(array, std::span<const SemanticId>(&node, 1));
        const auto index = constant(graph, "index", 1, "1'b0");
        const auto resultValue = readElement(graph, "result", array, std::span<const ValueId>(&index, 1));
        const auto consumer = tree.addNode(tree.root(), "result");
        graph.setOpSemanticIds(graph.valueDef(resultValue), std::span<const SemanticId>(&consumer, 1));
        graph.setValueSemanticIds(resultValue, std::span<const SemanticId>(&consumer, 1));
        PassManager manager;
        manager.options().graphThreads = 2;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const auto result = entry == 0 ? manager.run(design, diagnostics) :
            entry == 1 ? manager.runGraph(graph, diagnostics) : manager.runGraphPipeline(design, diagnostics);
        if (!result.success || !result.changed || diagnostics.hasError() || tree.contains(node) ||
            !tree.contains(consumer) || !tree.isFlat() || !graph.validateSemanticTree().empty())
            return fail("split-static-array failed to replace the F28 array Node");
        std::map<std::string, SemanticId> nodes;
        for (const auto id : tree.nodeIds()) nodes.emplace(std::string(tree.name(id)), id);
        if (nodes.size() != 3 || !nodes.contains("array_0") || !nodes.contains("array_1") ||
            graph.semanticNodeAnchors(nodes.at("array_0")) != std::vector<ValueId>{a} ||
            graph.semanticNodeAnchors(nodes.at("array_1")) != std::vector<ValueId>{b} ||
            graph.opKind(graph.valueDef(resultValue)) != ::wolvrix::lib::dialect::grh::op::assign)
            return fail("all scalar Node anchors and the retained consumer must be exact");
    }
    {
        Design design;
        auto &graph = design.createGraph("semantic_member_cones");
        std::array<ValueId, 4> inputs;
        for (std::size_t index = 0; index < inputs.size(); ++index) {
            const auto name = "input" + std::to_string(index);
            inputs[index] = graph.createValue(graph.internSymbol(name), 8, false);
            graph.bindInputPort(name, inputs[index]);
        }
        const auto binary = [&](const std::string &name, OperationKind kind, ValueId lhs, ValueId rhs) {
            const auto value = graph.createValue(graph.internSymbol(name), 8, false);
            const auto operation = graph.createOperation(kind, graph.internSymbol(name + "_op"));
            graph.addOperand(operation, lhs);
            graph.addOperand(operation, rhs);
            graph.addResult(operation, value);
            return value;
        };
        const auto low = binary("low", ::wolvrix::lib::dialect::grh::op::add, inputs[0], inputs[1]);
        const auto high = binary("high", ::wolvrix::lib::dialect::grh::op::bitXor, inputs[2], inputs[3]);
        const auto array = arrayCreate(graph, "array", std::array<ValueId, 2>{low, high});
        const auto arrayOperation = graph.valueDef(array);
        const auto zero = constant(graph, "zero", 1, "1'b0");
        const auto one = constant(graph, "one", 1, "1'b1");
        const auto out0 = readElement(graph, "out0", array, std::span<const ValueId>(&zero, 1));
        const auto out1 = readElement(graph, "out1", array, std::span<const ValueId>(&one, 1));
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_member_cones");
        const auto parent = tree.addNode(tree.root(), "array");
        for (const auto operation : {graph.valueDef(low), graph.valueDef(high), arrayOperation})
            graph.setOpSemanticIds(operation, std::span<const SemanticId>(&parent, 1));
        graph.setValueSemanticIds(array, std::span<const SemanticId>(&parent, 1));
        for (const auto value : {out0, out1}) {
            const auto name = std::string(graph.symbolText(graph.valueSymbol(value)));
            const auto node = tree.addNode(tree.root(), name);
            graph.setOpSemanticIds(graph.valueDef(value), std::span<const SemanticId>(&node, 1));
            graph.setValueSemanticIds(value, std::span<const SemanticId>(&node, 1));
        }
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        std::map<std::string, SemanticId> nodes;
        for (const auto id : tree.nodeIds()) nodes.emplace(std::string(tree.name(id)), id);
        if (!result.success || diagnostics.hasError() || !nodes.contains("array_0") || !nodes.contains("array_1") ||
            graph.semanticNodeOperations(nodes.at("array_0")) != std::vector<OperationId>{graph.valueDef(low)} ||
            graph.semanticNodeOperations(nodes.at("array_1")) != std::vector<OperationId>{graph.valueDef(high)} ||
            graph.findValue("array") || !graph.validateSemanticTree().empty())
            return fail("scalar Nodes must contain their exact Add/Xor cones and no obsolete packed scaffold");
    }
    for (const std::size_t chainLength : {1u, 3u}) {
        Design design;
        auto &graph = design.createGraph("semantic_collision");
        const std::array<ValueId, 4> elements{
            constant(graph, "a", 8, "8'h12"), constant(graph, "b", 8, "8'h34"),
            constant(graph, "c", 8, "8'h56"), constant(graph, "d", 8, "8'h78")};
        const auto array = arrayCreate(graph, "array", elements);
        const auto index = constant(graph, "index", 2, "2'd3");
        readElement(graph, "selected", array, std::span<const ValueId>(&index, 1));
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_collision");
        const auto parent = tree.addNode(tree.root(), "r");
        struct OriginalNode { SemanticId id; std::string name; OperationId operation; ValueId anchor; };
        std::vector<OriginalNode> originals;
        std::string memberName = "r_3";
        for (std::size_t index = 0; index < chainLength; ++index) {
            const auto value = constant(graph, "old" + std::to_string(index), 8, "8'hff");
            const auto operation = graph.valueDef(value);
            const auto node = tree.addNode(tree.root(), memberName);
            graph.setOpSemanticIds(operation, std::span<const SemanticId>(&node, 1));
            graph.setValueSemanticIds(value, std::span<const SemanticId>(&node, 1));
            originals.push_back({node, memberName, operation, value});
            memberName += "_0";
        }
        graph.setOpSemanticIds(graph.valueDef(array), std::span<const SemanticId>(&parent, 1));
        graph.setValueSemanticIds(array, std::span<const SemanticId>(&parent, 1));
        ::wolvrix::lib::transform::SemanticExchangeOptions exchangeOptions;
        exchangeOptions.directory = "artifacts/f30-split-preserved-names-" + std::to_string(chainLength);
        exchangeOptions.pass = "split-static-array";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, exchangeOptions);
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || !result.changed || diagnostics.hasError() || tree.contains(parent) ||
            tree.size() != chainLength + elements.size() || !graph.validateSemanticTree().empty())
            return fail("semantic collisions must allocate unique new members without retaining the array");
        const auto member = tree.findNode(tree.root(), memberName);
        if (!member || graph.semanticNodeAnchors(member) != std::vector<ValueId>{elements[3]})
            return fail("the colliding r[3] member must use the first free suffix after all original names");
        for (const auto &original : originals)
            if (!tree.contains(original.id) || tree.name(original.id) != original.name ||
                graph.semanticNodeOperations(original.id) != std::vector<OperationId>{original.operation} ||
                graph.semanticNodeAnchors(original.id) != std::vector<ValueId>{original.anchor})
                return fail("original r_3 collision-chain IDs, names, operations and anchors must remain unchanged");
        exchange.finish("after-split-static-array");
        const auto before = contents(exchangeOptions.directory / "before.nodes.tsv");
        const auto after = contents(exchangeOptions.directory / "after.nodes.tsv");
        const auto evolution = contents(exchangeOptions.directory / "evolution.tsv");
        for (const auto &original : originals) {
            const auto row = "\n" + std::to_string(original.id) + "\t[\"" + original.name + "\"]\t" + original.name + "\n";
            if (before.find(row) == std::string::npos || after.find(row) == std::string::npos)
                return fail("native before/after inventories must preserve original collision-chain identities");
        }
        if (!exchange.finished() || evolution.find("\nlineage\t") == std::string::npos ||
            evolution.find("\"coordinates\":[3]") == std::string::npos)
            return fail("collision-safe naming must retain native split lineage with physical coordinates");
    }
    {
        Design design;
        auto &graph = design.createGraph("semantic_retired_parent_name");
        const auto x = constant(graph, "x", 8, "8'h12");
        const auto y = constant(graph, "y", 8, "8'h34");
        const auto earlyArray = arrayCreate(graph, "early", std::array<ValueId, 2>{x, y});
        const std::array<ValueId, 4> elements{
            constant(graph, "a", 8, "8'h56"), constant(graph, "b", 8, "8'h78"),
            constant(graph, "c", 8, "8'h9a"), constant(graph, "d", 8, "8'hbc")};
        const auto laterArray = arrayCreate(graph, "later", elements);
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_retired_parent_name");
        // Candidates follow their original Node IDs, so r_3 is retired before r[3] is named.
        const auto early = tree.addNode(tree.root(), "r_3");
        const auto later = tree.addNode(tree.root(), "r");
        graph.setOpSemanticIds(graph.valueDef(earlyArray), std::span<const SemanticId>(&early, 1));
        graph.setValueSemanticIds(earlyArray, std::span<const SemanticId>(&early, 1));
        graph.setOpSemanticIds(graph.valueDef(laterArray), std::span<const SemanticId>(&later, 1));
        graph.setValueSemanticIds(laterArray, std::span<const SemanticId>(&later, 1));
        if (!split(graph, design) || tree.contains(early) || tree.contains(later) ||
            tree.findNode(tree.root(), "r_3") || !tree.findNode(tree.root(), "r_3_0") ||
            !tree.findNode(tree.root(), "r_3_1") || tree.size() != 6)
            return fail("a retired original array name must remain reserved for the entire split pass");
        const auto member = tree.findNode(tree.root(), "r_3_0_0");
        if (!member || graph.semanticNodeAnchors(member) != std::vector<ValueId>{elements[3]})
            return fail("r[3] must avoid both the retired r_3 parent and its live r_3_0 member");
    }
    {
        Design design;
        auto &graph = design.createGraph("semantic_member_collision");
        const std::array<ValueId, 4> elements{
            constant(graph, "a", 8, "8'h12"), constant(graph, "b", 8, "8'h34"),
            constant(graph, "c", 8, "8'h56"), constant(graph, "d", 8, "8'h78")};
        const auto low = arrayCreate(graph, "low", std::span<const ValueId>(elements).first(2));
        const auto high = arrayCreate(graph, "high", std::span<const ValueId>(elements).last(2));
        const auto firstArray = arrayCreate(graph, "matrix", std::array<ValueId, 2>{low, high},
                                            std::array<int64_t, 1>{2});
        const auto x = constant(graph, "x", 8, "8'h9a");
        const auto y = constant(graph, "y", 8, "8'hbc");
        const auto secondArray = arrayCreate(graph, "row", std::array<ValueId, 2>{x, y});
        const auto dynamicIndex = graph.createValue(graph.internSymbol("index"), 1, false);
        graph.bindInputPort("index", dynamicIndex);
        const auto zero = constant(graph, "zero", 1, "1'b0");
        const auto selected = readElement(graph, "selected", secondArray,
                                          std::span<const ValueId>(&dynamicIndex, 1));
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_member_collision");
        const auto first = tree.addNode(tree.root(), "r");
        const auto second = tree.addNode(tree.root(), "r_0");
        for (const auto value : {low, high, firstArray})
            graph.setOpSemanticIds(graph.valueDef(value), std::span<const SemanticId>(&first, 1));
        graph.setValueSemanticIds(firstArray, std::span<const SemanticId>(&first, 1));
        graph.setOpSemanticIds(graph.valueDef(secondArray), std::span<const SemanticId>(&second, 1));
        graph.setValueSemanticIds(secondArray, std::span<const SemanticId>(&second, 1));
        if (!split(graph, design) || tree.contains(first) || !tree.contains(second))
            return fail("the first family must split while its independent dynamic peer stays intact");
        const auto existing = tree.findNode(tree.root(), "r_0_0");
        if (!existing) return fail("the first family did not create its [0,0] member");
        const auto existingOperations = graph.semanticNodeOperations(existing);
        const auto existingAnchors = graph.semanticNodeAnchors(existing);
        graph.replaceOperand(graph.valueDef(selected), 1, zero);
        ::wolvrix::lib::transform::SemanticExchangeOptions exchangeOptions;
        exchangeOptions.directory = "artifacts/f30-split-existing-member";
        exchangeOptions.pass = "split-static-array";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, exchangeOptions);
        if (!split(graph, design) || tree.contains(second) || !tree.contains(existing) ||
            tree.name(existing) != "r_0_0" ||
            graph.semanticNodeOperations(existing) != existingOperations ||
            graph.semanticNodeAnchors(existing) != existingAnchors ||
            !tree.findNode(tree.root(), "r_0_0_0") || !tree.findNode(tree.root(), "r_0_1_0"))
            return fail("a later family must suffix new children and never rename an earlier split member");
        exchange.finish("after-split-static-array");
        const auto row = "\n" + std::to_string(existing) + "\t[\"r_0_0\"]\tr_0_0\n";
        if (contents(exchangeOptions.directory / "before.nodes.tsv").find(row) == std::string::npos ||
            contents(exchangeOptions.directory / "after.nodes.tsv").find(row) == std::string::npos ||
            !exchange.finished())
            return fail("native trace inventories must preserve an already-created member's public identity");
    }
    {
        Design design;
        auto &graph = design.createGraph("semantic_dynamic");
        const auto a = constant(graph, "a", 8, "8'h12");
        const auto b = constant(graph, "b", 8, "8'h34");
        const auto array = arrayCreate(graph, "array", std::array<ValueId, 2>{a, b});
        const auto index = graph.createValue(graph.internSymbol("index"), 1, false);
        graph.bindInputPort("index", index);
        const auto selected = readElement(graph, "selected", array, std::span<const ValueId>(&index, 1));
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_dynamic");
        const auto parent = tree.addNode(tree.root(), "array");
        graph.setOpSemanticIds(graph.valueDef(array), std::span<const SemanticId>(&parent, 1));
        graph.setValueSemanticIds(array, std::span<const SemanticId>(&parent, 1));
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || result.changed || diagnostics.hasError() || !tree.contains(parent) ||
            tree.size() != 1 || graph.opKind(graph.valueDef(selected)) != ::wolvrix::lib::dialect::grh::op::sliceArray)
            return fail("a dynamic array consumer must retain its original Node identity");
    }
    {
        Design design;
        auto &graph = design.createGraph("semantic_state");
        const LogicalType type{ValueType::Logic, 16, false, LogicDomain::FourState, {1, 2}};
        const auto state = makeState(graph, "r", type, {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"});
        const auto current = readState(graph, "current", "r", type, {}, false);
        const auto a = constant(graph, "a", 8, "8'h56");
        const auto b = constant(graph, "b", 8, "8'h78");
        const auto row = arrayCreate(graph, "row", std::array<ValueId, 2>{a, b});
        const auto next = arrayCreate(graph, "next", std::array<ValueId, 1>{row}, std::array<int64_t, 1>{2});
        const auto enable = constant(graph, "enable", 1, "1'b1");
        const auto clock = constant(graph, "clock", 1, "1'b1");
        const auto writer = writeState(graph, "writer", "r", ::wolvrix::lib::dialect::grh::op::registerWritePort,
            std::array<ValueId, 3>{enable, next, clock}, 7);
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_state");
        const auto beforeCurrent = tree.addNode(tree.root(), "r");
        const auto beforeNext = tree.addNode(tree.root(), "r$NEXT");
        for (const auto operation : {state, graph.valueDef(current)})
            graph.setOpSemanticIds(operation, std::span<const SemanticId>(&beforeCurrent, 1));
        graph.setValueSemanticIds(current, std::span<const SemanticId>(&beforeCurrent, 1));
        for (const auto operation : {graph.valueDef(a), graph.valueDef(b), graph.valueDef(row),
                                     graph.valueDef(next), graph.valueDef(enable), graph.valueDef(clock), writer})
            graph.setOpSemanticIds(operation, std::span<const SemanticId>(&beforeNext, 1));
        SplitStaticArrayOptions options;
        options.traceSemanticNodes = "artifacts/f29-state-nodes.jsonl";
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>(options));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || !result.changed || diagnostics.hasError() || tree.contains(beforeCurrent) ||
            tree.contains(beforeNext) || tree.size() != 4 || !graph.validateSemanticTree().empty()) {
            for (const auto &message : diagnostics.messages()) std::cerr << message.message << '\n';
            for (const auto &error : graph.validateSemanticTree()) std::cerr << error << '\n';
            return fail("current/next array Nodes must be replaced together");
        }
        std::map<std::string, SemanticId> nodes;
        for (const auto id : tree.nodeIds()) nodes.emplace(std::string(tree.name(id)), id);
        for (int element = 0; element < 2; ++element) {
            const std::string target = "r_" + std::to_string(element);
            for (const auto name : {target, "r$NEXT_" + std::to_string(element)}) {
                if (!nodes.contains(name) || graph.semanticNodeAnchors(nodes.at(name)).empty())
                    return fail("current/next scalar Nodes require actual scalar anchors");
                for (const auto operation : graph.semanticNodeOperations(nodes.at(name))) {
                    const auto reg = graph.opAttrRange(operation).find("regSymbol");
                    if (reg && reg->value().asString() != target)
                        return fail("a scalar Node contains another member's state port");
                }
            }
        }
        std::ifstream trace(options.traceSemanticNodes);
        const std::string evidence((std::istreambuf_iterator<char>(trace)), {});
        if (evidence.find("\"action\":\"replace\"") == std::string::npos ||
            evidence.find("\"reason\":\"state_array_split\"") == std::string::npos ||
            evidence.find("\"replayComplete\":true") == std::string::npos)
            return fail("state Node replacement requires a closed native add/delete/replace trace");
    }
    {
        Design design;
        auto &graph = design.createGraph("semantic_family_collision");
        const LogicalType type{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
        const auto state = makeState(graph, "r", type, {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"});
        const auto current = readState(graph, "current", "r", type, {}, false);
        const auto port = graph.createValue(graph.internSymbol("port"), 1, false);
        graph.bindInputPort("port", port);
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_family_collision");
        const auto first = tree.addNode(tree.root(), "r");
        const auto alias = tree.addNode(tree.root(), "r_0");
        const auto blocker = tree.addNode(tree.root(), "r_0_0_0");
        graph.setOpSemanticIds(state, std::array<SemanticId, 2>{first, alias});
        graph.setOpSemanticIds(graph.valueDef(current), std::array<SemanticId, 2>{first, alias});
        graph.setValueSemanticIds(current, std::array<SemanticId, 2>{first, alias});
        graph.setValueSemanticIds(port, std::span<const SemanticId>(&blocker, 1));
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || !result.changed || diagnostics.hasError() || tree.size() != 5 ||
            tree.contains(first) || tree.contains(alias) || tree.name(blocker) != "r_0_0_0" ||
            !tree.findNode(tree.root(), "r_0_0") || !tree.findNode(tree.root(), "r_1") ||
            !tree.findNode(tree.root(), "r_0_0_0_0") || !tree.findNode(tree.root(), "r_0_1") ||
            graph.semanticNodeAnchors(blocker) != std::vector<ValueId>{port} ||
            graph.findOperation("r") || !graph.findOperation("r_0") || !graph.findOperation("r_1") ||
            !graph.validateSemanticTree().empty())
            return fail("state owner families must reserve future member names and preserve occupied I/O Nodes");
    }
    for (const bool observableRead : {false, true}) {
        Design design;
        auto &graph = design.createGraph("indexed_state_forwarder");
        const LogicalType scalar{ValueType::Logic, 8, false, LogicDomain::FourState, {}};
        const LogicalType array{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
        const auto declaration = makeState(graph, "r", array, {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h5634"});
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto state = graph.addSemanticNode({0, tree.root(), "r", {declaration}, {}});
        const auto zero = constant(graph, "zero", 1, "1'b0");
        const auto one = constant(graph, "one", 1, "1'b1");
        const auto first = readState(graph, "first", "r", scalar, std::array{zero}, false);
        const auto second = readState(graph, "second", "r", scalar, std::array{one}, false);
        const auto packed = arrayCreate(graph, "packed", std::array{first, second});
        const auto port = graph.addSemanticNode(
            {0, tree.root(), "port", {graph.valueDef(packed)}, {packed}});
        constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
        graph.addSemanticBoundaryUse({state, port, first, graph.valueDef(first), noSlot, "data"});
        graph.addSemanticBoundaryUse({state, port, second, graph.valueDef(second), noSlot, "data"});
        if (observableRead) graph.bindOutputPort("live_read", first);
        const auto selected = readElement(graph, "read", packed, std::array{zero});
        const auto selection = graph.valueDef(selected);
        const auto consumer = graph.addSemanticNode({0, tree.root(), "consumer", {selection}, {selected}});
        graph.addSemanticBoundaryUse({port, consumer, packed, selection, 0, "data"});

        if (!split(graph, design, false))
            return fail("static register read and array consumer did not split");
        const auto source = tree.findNode(tree.root(), "r_0");
        const auto view = tree.findNode(tree.root(), "port_0");
        const auto read = graph.valueDef(first);
        if (!source || bool(view) != observableRead || tree.contains(port))
            return fail("split array did not replace the forwarding member with the expected identity");
        if (graph.opKind(read) != ::wolvrix::lib::dialect::grh::op::registerReadPort ||
            graph.opOperands(selection).size() != 1 || graph.opOperands(selection)[0] != first)
            return fail("split array did not route the original consumer slot to the scalar read");
        if (graph.semanticBoundaryUsesForNode(consumer) !=
                std::vector<SemanticBoundaryUse>{{view ? view : source, consumer, first, selection, 0, "data"}})
            return fail("split array did not forward the selected state member at the original consumer slot");
        if (view && graph.semanticBoundaryUsesForNode(view) !=
                std::vector<SemanticBoundaryUse>{{source, view, first, {}, noSlot, "data"}})
            return fail("split array lost the source of an observable member");
        if (!graph.validateSemanticTree().empty())
            return fail("split array retirement left an invalid boundary");
    }
    {
        Design design;
        auto &graph = design.createGraph("named_singleton_array");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto input = graph.createValue(graph.internSymbol("input"), 5, false);
        graph.bindInputPort("input", input);
        const auto source = graph.addSemanticNode({0, tree.root(), "input", {}, {input}});
        const auto array = arrayCreate(graph, "array", std::array{input});
        const auto packed = graph.addSemanticNode({0, tree.root(), "array", {graph.valueDef(array)}, {array}});
        graph.addSemanticBoundaryUse({source, packed, input, graph.valueDef(array), 0, "data"});
        const auto index = constant(graph, "index", 1, "1'b0");
        const auto selected = graph.createValue(graph.internSymbol("selected"), 5, false);
        const auto selection = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
        graph.addOperand(selection, array);
        graph.addOperand(selection, index);
        graph.addResult(selection, selected);
        graph.bindOutputPort("selected", selected);
        const auto consumer = graph.addSemanticNode({0, tree.root(), "selected", {selection}, {selected}});
        graph.addSemanticBoundaryUse({packed, consumer, array, selection, 0, "data"});
        if (!split(graph, design, false)) return fail("named singleton array was not split");
        const auto member = tree.findNode(tree.root(), "array");
        if (!member || tree.findNode(tree.root(), "array_0") || graph.semanticNodeAnchors(member).size() != 1)
            return fail("singleton member did not retain the original array name");
        const auto anchor = graph.semanticNodeAnchors(member).front();
        const auto assign = graph.valueDef(anchor);
        if (!graph.valueShape(anchor).empty() || graph.opKind(assign) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.opOperands(assign).front() != input ||
            graph.semanticBoundaryUsesForNode(member) !=
                std::vector<SemanticBoundaryUse>{{source, member, input, assign, 0, "data"}} ||
            graph.opOperands(selection).front() != anchor ||
            graph.semanticBoundaryUsesForNode(consumer) !=
                std::vector<SemanticBoundaryUse>{{member, consumer, anchor, selection, 0, "data"}})
            return fail("singleton member lost its scalar RHS or its consumer boundary");
        if (!graph.validateSemanticTree().empty())
            return fail("singleton scalarization left invalid provenance");
    }
    {
        Design design;
        auto &graph = design.createGraph("named_member_bit_slice");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto own = [&](const std::string &name, ValueId value) {
            return graph.addSemanticNode({0, tree.root(), name, {graph.valueDef(value)}, {value}});
        };
        const LogicalType stateType{ValueType::Logic, 8, false, LogicDomain::FourState, {2}};
        makeState(graph, "r", stateType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h52"});
        const auto state = readState(graph, "current", "r", stateType, {}, false);
        const auto index = constant(graph, "index", 1, "1'b0");
        const auto word = graph.createValue(graph.internSymbol("word"), 4, false);
        const auto wordRead = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
        graph.addOperand(wordRead, state);
        graph.addOperand(wordRead, index);
        graph.addResult(wordRead, word);
        const auto original = own("word", word);
        const auto other = constant(graph, "other", 4, "4'h7");
        const auto array = arrayCreate(graph, "array", std::array{word, other});
        const auto source = own("array", array);
        graph.addSemanticBoundaryUse({original, source, word, graph.valueDef(array), 0, "data"});
        const auto selected = graph.createValue(graph.internSymbol("selected"), 4, false);
        const auto selection = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
        graph.addOperand(selection, array);
        graph.addOperand(selection, index);
        graph.addResult(selection, selected);
        const auto bit = staticSlice(graph, "bit", selected, 1, 1, true);
        const auto slice = graph.valueDef(bit);
        const auto target = graph.addSemanticNode({0, tree.root(), "consumer", {selection, slice}, {bit}});
        graph.addSemanticBoundaryUse({source, target, array, selection, 0, "data"});

        if (!split(graph, design, false)) return fail("named static array member was not split");
        const auto member = tree.findNode(tree.root(), "array_0");
        if (!member || graph.semanticNodeAnchors(member).size() != 1)
            return fail("named bit slice lost its array member anchor");
        const auto anchor = graph.semanticNodeAnchors(member).front();
        if (graph.semanticNodeAnchors(original) == std::vector<ValueId>{anchor})
            return fail("named bit slice shares an anchor with its producer");
        if (!dce(design, false) || graph.opKind(slice) != ::wolvrix::lib::dialect::grh::op::sliceStatic ||
            graph.opOperands(slice).front() != anchor ||
            graph.opAttrRange(slice).find("sliceStart")->value().get<int64_t>() != 1 ||
            graph.semanticBoundaryUsesForNode(target) !=
                std::vector<SemanticBoundaryUse>{{member, target, anchor, slice, 0, "data"}})
            return fail("static array member slice lost its bit coordinate or provenance after DCE");
        if (!graph.validateSemanticTree().empty())
            return fail("named member bit slice left invalid provenance");
    }
    {
        Design design;
        auto &graph = design.createGraph("static_member_with_packed_consumer");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto own = [&](const std::string &name, ValueId value) {
            return graph.addSemanticNode({0, tree.root(), name, {graph.valueDef(value)}, {value}});
        };
        const auto data = graph.createValue(graph.internSymbol("data"), 2, false);
        const auto select = graph.createValue(graph.internSymbol("select"), 1, false);
        graph.bindInputPort("data", data);
        graph.bindInputPort("select", select);
        const auto low = staticSlice(graph, "low", data, 0, 1);
        const auto high = staticSlice(graph, "high", data, 1, 1);
        const auto lowNode = own("low", low);
        const auto highNode = own("high", high);
        const auto packed = arrayCreate(graph, "packed", std::array{low, high});
        const auto packedOp = graph.valueDef(packed);
        const auto packedNode = own("packed", packed);
        graph.addSemanticBoundaryUse({lowNode, packedNode, low, packedOp, 0, "data"});
        graph.addSemanticBoundaryUse({highNode, packedNode, high, packedOp, 1, "data"});

        const auto zero = constant(graph, "zero", 1, "1'b0");
        const auto lane = readElement(graph, "lane", packed, std::array{zero});
        const auto laneOp = graph.valueDef(lane);
        const auto laneNode = own("lane", lane);
        graph.addSemanticBoundaryUse({packedNode, laneNode, packed, laneOp, 0, "data"});

        const auto alternate = arrayCreate(graph, "alternate", std::array{zero, zero});
        const auto mux = graph.createOperation(::wolvrix::lib::dialect::grh::op::mux);
        const auto selected = graph.createValue(graph.internSymbol("selected"), graph.valueLogicalType(packed));
        graph.addOperand(mux, select);
        graph.addOperand(mux, packed);
        graph.addOperand(mux, alternate);
        graph.addResult(mux, selected);
        graph.setAttr(mux, "firrtl.when", true);
        const auto selectedNode = own("selected", selected);
        graph.addSemanticBoundaryUse({packedNode, selectedNode, packed, mux, 1, "data"});
        const auto one = constant(graph, "one", 1, "1'b1");
        readElement(graph, "mux_low", selected, std::array{zero});
        readElement(graph, "mux_high", selected, std::array{one});

        if (!split(graph, design, false)) return fail("mixed array consumers did not split");
        std::size_t projectedWhens = 0;
        for (const auto op : graph.operations()) {
            if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::mux ||
                graph.opOperands(op).front() != select || graph.valueWidth(graph.opResults(op).front()) != 1)
                continue;
            if (!readAttribute<bool>(graph, op, "firrtl.when").value_or(false))
                return fail("scalar mux lost its FIRRTL when condition");
            ++projectedWhens;
        }
        if (projectedWhens != 2) return fail("expected one projected when mux for each member");
        const auto member = tree.findNode(tree.root(), "packed_0");
        if (!member || graph.semanticNodeAnchors(member).size() != 1)
            return fail("mixed array consumers lost the selected member");
        const auto anchor = graph.semanticNodeAnchors(member).front();
        const auto assignment = graph.valueDef(anchor);
        if (graph.opKind(assignment) != ::wolvrix::lib::dialect::grh::op::assign || graph.opOperands(assignment).front() != low ||
            graph.semanticBoundaryUsesForNode(member) !=
                std::vector<SemanticBoundaryUse>{{lowNode, member, low, assignment, 0, "data"}} ||
            graph.opOperands(laneOp).front() != anchor || !graph.validateSemanticTree().empty())
            return fail("mixed array consumers lost the member's named assignment");
    }
    for (const bool repack : {false, true}) {
        Design design;
        auto &graph = design.createGraph("named_array_member_forwarding");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto own = [&](const std::string &name, ValueId value) {
            return graph.addSemanticNode({0, tree.root(), name, {graph.valueDef(value)}, {value}});
        };
        const auto a = constant(graph, "a", 4, "4'h1");
        const auto b = constant(graph, "b", 4, "4'h2");
        const auto c = constant(graph, "c", 4, "4'h4");
        const auto d = constant(graph, "d", 4, "4'h8");
        const auto row0 = arrayCreate(graph, "row0", std::array{a, b});
        const auto row1 = arrayCreate(graph, "row1", std::array{c, d});
        const auto shape = std::array<int64_t, 2>{2, 2};
        const auto upstream = arrayCreate(graph, "upstream", std::array{row0, row1}, std::array<int64_t, 1>{2});
        const auto upstreamNode = own("upstream", upstream);
        const auto zero = constant(graph, "zero", 1, "1'b0");
        const auto one = constant(graph, "one", 1, "1'b1");
        auto packed = upstream;
        std::vector<OperationId> reads;
        if (repack) {
            const auto extract = [&](ValueId index) {
                const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
                const auto row = graph.createValue(graph.valueLogicalType(row0));
                graph.addOperand(op, upstream);
                graph.addOperand(op, index);
                graph.addResult(op, row);
                reads.push_back(op);
                return row;
            };
            const auto first = extract(one);
            const auto second = extract(zero);
            const auto concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat);
            packed = graph.createValue(16, false);
            graph.addOperand(concat, second);
            graph.addOperand(concat, first);
            graph.addResult(concat, packed);
        }
        const auto downstream = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "downstream", packed, shape);
        const auto downstreamNode = own("downstream", downstream);
        if (!repack) reads.push_back(graph.valueDef(downstream));
        for (const auto read : reads)
            graph.addSemanticBoundaryUse({upstreamNode, downstreamNode, upstream, read, 0, "data"});
        readElement(graph, "out", downstream, std::array{zero, one});
        if (!split(graph, design, false)) return fail("named array lane was not split");
        const auto source = tree.findNode(tree.root(), repack ? "upstream_1_1" : "upstream_0_1");
        const auto target = tree.findNode(tree.root(), "downstream_0_1");
        if (!source || !target) return fail("named array lane lost its index");
        const auto sourceValue = graph.semanticNodeAnchors(source).front();
        const auto targetValue = graph.semanticNodeAnchors(target).front();
        const auto assignment = graph.valueDef(targetValue);
        if (graph.opKind(assignment) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.opOperands(assignment).front() != sourceValue ||
            graph.semanticBoundaryUsesForNode(target) !=
                std::vector<SemanticBoundaryUse>{{source, target, sourceValue, assignment, 0, "data"}})
            return fail("named array lane lost its source member");
        if (!graph.validateSemanticTree().empty())
            return fail("named array lane left invalid provenance");
    }
    for (const bool dynamicOnUpstream : {false, true}) {
        Design design;
        auto &graph = design.createGraph("semantic_array_boundaries");
        const auto a = constant(graph, "a", 8, "8'h12");
        const auto b = constant(graph, "b", 8, "8'h34");
        const auto upstream = arrayCreate(graph, "upstream", std::array<ValueId, 2>{a, b});
        const auto downstream = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "downstream", upstream, std::array<int64_t, 1>{2});
        const auto index = graph.createValue(graph.internSymbol("index"), 1, false);
        graph.bindInputPort("index", index);
        const auto zero = constant(graph, "zero", 1, "1'b0");
        readElement(graph, "dynamic", dynamicOnUpstream ? upstream : downstream,
                    std::span<const ValueId>(&index, 1));
        readElement(graph, "static", dynamicOnUpstream ? downstream : upstream,
                    std::span<const ValueId>(&zero, 1));
        const auto retainedStatic = readElement(graph, "retainedStatic", downstream,
                    std::span<const ValueId>(&zero, 1));
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_array_boundaries");
        const auto beforeUpstream = tree.addNode(tree.root(), "upstream");
        const auto beforeDownstream = tree.addNode(tree.root(), "downstream");
        graph.setOpSemanticIds(graph.valueDef(upstream), std::span<const SemanticId>(&beforeUpstream, 1));
        graph.setValueSemanticIds(upstream, std::span<const SemanticId>(&beforeUpstream, 1));
        graph.setOpSemanticIds(graph.valueDef(downstream), std::span<const SemanticId>(&beforeDownstream, 1));
        graph.setValueSemanticIds(downstream, std::span<const SemanticId>(&beforeDownstream, 1));
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || tree.contains(beforeUpstream) != dynamicOnUpstream ||
            !tree.contains(beforeDownstream) || !graph.validateSemanticTree().empty() ||
            graph.opKind(graph.valueDef(retainedStatic)) != ::wolvrix::lib::dialect::grh::op::sliceArray ||
            graph.opOperands(graph.valueDef(retainedStatic))[0] != downstream)
            return fail("array decisions must stop at named boundaries and respect an unsplit upstream Node");
        if (!dynamicOnUpstream && (graph.findValue("upstream") != upstream ||
            graph.opOperands(graph.valueDef(downstream))[0] != upstream || tree.contains(beforeUpstream)))
            return fail("a live packed view for a retained alias must not retain the replaced parent Node identity");
    }
    if (const char *directory = std::getenv("WOLVRIX_NODE_EVOLUTION_TEST_DIR"))
    {
        Design design;
        Graph &graph = design.createGraph("native_replay_metadata");
        const ValueId old = constant(graph, "old", 8, "8'h12");
        const OperationId producer = graph.valueDef(old);
        const ValueId input = graph.createValue(graph.internSymbol("input"), 8, false);
        const ValueId busInput = graph.createValue(graph.internSymbol("bus_input"), 8, false);
        const ValueId busOutput = graph.createValue(graph.internSymbol("bus_output"), 8, false);
        const ValueId oe = graph.createValue(graph.internSymbol("oe"), 1, false);
        graph.bindInputPort("source", input);
        graph.bindOutputPort("sink", old);
        graph.bindInoutPort("bus", busInput, busOutput, oe);
        graph.addDeclaredSymbol(graph.valueSymbol(old));
        const auto group = graph.addGenerateGroup(graph.internSymbol("scope"), graph.internSymbol("item"));
        graph.addGenerateGroupSymbol(group, graph.valueSymbol(old));
        graph.setMetadata("revision", int64_t{1});
        graph.setAttr(producer, "boolean", true);
        graph.setAttr(producer, "integer", int64_t{7});
        graph.setAttr(producer, "double", 0.125);
        graph.setAttr(producer, "string", std::string("quoted \" text\\line\n"));
        graph.setAttr(producer, "booleans", std::vector<bool>{true, false});
        graph.setAttr(producer, "integers", std::vector<int64_t>{-4, 8});
        graph.setAttr(producer, "doubles", std::vector<double>{0.25, -0.5});
        graph.setAttr(producer, "strings", std::vector<std::string>{"a", "b\tc"});
        graph.setOpSrcLoc(producer, {"source.fir", 2, 3, 4, 5, "firrtl", "ingest", "before"});
        graph.setValueSrcLoc(old, {"source.fir", 6, 7, 8, 9, "firrtl", "ingest", "value"});
        const auto path = std::filesystem::path(directory) / "fixtures" / "native_replay_metadata.jsonl";
        GraphEvolutionTrace trace(graph, path.string(), "native-replay-fixture");
        graph.setMetadata("revision", int64_t{2});
        graph.setAttr(producer, "integer", int64_t{9});
        graph.eraseAttr(producer, "boolean");
        graph.setOpSrcLoc(producer, {"new.fir", 12, 13, 14, 15, "firrtl", "split", "after"});
        graph.removeOutputPort("sink");
        graph.bindOutputPort("renamed_sink", old);
        graph.setValueSymbol(old, graph.internSymbol("renamed_value"));
        graph.removeDeclaredSymbol(graph.lookupSymbol("old"));
        graph.addDeclaredSymbol(graph.valueSymbol(old));
        graph.addGenerateGroupSymbol(group, graph.valueSymbol(old));
        trace.step("rewrite", "fixture_metadata_changed",
            {GraphEvolutionTrace::graphRef(graph), GraphEvolutionTrace::ref(producer), GraphEvolutionTrace::ref(old)},
            {GraphEvolutionTrace::graphRef(graph), GraphEvolutionTrace::ref(producer), GraphEvolutionTrace::ref(old)});
        const ValueId fresh = constant(graph, "fresh", 8, "8'h34");
        trace.step("create", "fixture_entity_created", {},
            {GraphEvolutionTrace::ref(graph.valueDef(fresh)), GraphEvolutionTrace::ref(fresh)});
        trace.finish();
        std::ifstream result(path);
        const std::string content((std::istreambuf_iterator<char>(result)), {});
        if (content.find("\"replayComplete\":true") == std::string::npos)
            return fail("native replay fixture did not account for complete metadata");

        const auto negative = std::filesystem::path(directory) / "negative" / "unexplained.jsonl";
        GraphEvolutionTrace unexplained(graph, negative.string(), "native-replay-negative");
        graph.setAttr(producer, "integer", int64_t{10});
        unexplained.finish();
        std::ifstream rejected(negative);
        const std::string rejectedContent((std::istreambuf_iterator<char>(rejected)), {});
        if (rejectedContent.find("\"replayComplete\":false") == std::string::npos ||
            rejectedContent.find("boundary_change_without_native_event") == std::string::npos)
            return fail("native replay accepted an unrecorded boundary change");

        const auto retainedPath = std::filesystem::path(directory) / "negative" / "retained_mutation.jsonl";
        GraphEvolutionTrace retained(graph, retainedPath.string(), "native-replay-negative");
        graph.setAttr(producer, "integer", int64_t{11});
        retained.retain(producer, "fixture_retained_after_mutation");
        retained.finish();
        std::ifstream retainedResult(retainedPath);
        const std::string retainedContent((std::istreambuf_iterator<char>(retainedResult)), {});
        if (retainedContent.find("\"replayComplete\":false") == std::string::npos)
            return fail("native replay accepted a retain-only explanation for a mutation");
    }


    for (const auto &[literal, width] : {
             std::pair<const char *, int32_t>{"4'b1_0", 4},
             std::pair<const char *, int32_t>{"8'h12", 2}})
    {
        Design design;
        Graph &graph = design.createGraph("index_literal_projection");
        const std::array<ValueId, 3> elements{
            constant(graph, "e0", 8, "8'd1"), constant(graph, "e1", 8, "8'd2"),
            constant(graph, "e2", 8, "8'd3")};
        const ValueId array = arrayCreate(graph, "array", elements);
        const ValueId index = constant(graph, "index", width, literal);
        const ValueId read = readElement(graph, "out", array, std::span<const ValueId>(&index, 1));
        if (!split(graph, design) || graph.opKind(graph.valueDef(read)) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.opOperands(graph.valueDef(read))[0] != elements[2])
            return fail("static array index did not respect literal separators and value width");
    }

    for (const bool sourceSigned : {false, true})
    {
        Design design;
        Graph &graph = design.createGraph("index_signedness_alias");
        std::vector<ValueId> elements;
        for (int64_t i = 0; i < 16; ++i)
            elements.push_back(constant(graph, "e" + std::to_string(i), 8, "8'd" + std::to_string(i + 1)));
        const ValueId array = arrayCreate(graph, "array", elements);
        const ValueId source = graph.createValue(graph.internSymbol("index_source"), 8, sourceSigned);
        const OperationId sourceOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                           graph.internSymbol("index_source_op"));
        graph.addResult(sourceOp, source);
        graph.setAttr(sourceOp, "constValue", std::string(sourceSigned ? "4'hf" : "4'shf"));
        const ValueId index = graph.createValue(graph.internSymbol("index"), 8, !sourceSigned);
        const OperationId assign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("index_op"));
        graph.addOperand(assign, source);
        graph.addResult(assign, index);
        const ValueId read = readElement(graph, "out", array, std::span<const ValueId>(&index, 1));

        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError())
            return fail("split failed on a signedness-changing index assign");
        const OperationId readOp = graph.valueDef(read);
        if (sourceSigned) {
            if (graph.opKind(readOp) != ::wolvrix::lib::dialect::grh::op::sliceArray)
                return fail("out-of-range unsigned index 255 was incorrectly split at element 15");
        } else if (graph.opKind(readOp) != ::wolvrix::lib::dialect::grh::op::assign ||
                   graph.opOperands(readOp)[0] != elements[15]) {
            return fail("signed index view did not select the producer's zero-extended element 15");
        }
    }

    {
        ConcatFixture fixture;
        Graph &graph = *fixture.graph;
        if (!split(graph, fixture.design)) return fail("concat/assign array was not split");
        if (graph.opKind(graph.valueDef(fixture.read)) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.opOperands(graph.valueDef(fixture.read)).size() != 1 ||
            graph.opOperands(graph.valueDef(fixture.read))[0] != graph.findValue("e0"))
            return fail("static concat read did not select element zero directly");
        if (!dce(fixture.design)) return fail("default DCE failed after array splitting");
        if (graph.findValue("array").valid() || graph.findValue("packed").valid() ||
            graph.findValue("e1").valid() || graph.findValue("e2").valid() ||
            !graph.findValue("e0").valid())
            return fail("default DCE retained the declared aggregate or its unread elements");
        if (graph.isDeclaredSymbol(graph.lookupSymbol("array")))
            return fail("aggregate declaration or semantic node was not reclaimed");
    }

    {
        ConcatFixture fixture;
        Graph &graph = *fixture.graph;
        if (!split(graph, fixture.design)) return fail("explicit-protection fixture was not split");
        if (!dce(fixture.design, true)) return fail("explicit-protection DCE failed");
        if (!graph.findValue("array").valid() || !graph.findValue("packed").valid() ||
            !graph.findValue("e1").valid() || !graph.findValue("e2").valid() ||
            !graph.isDeclaredSymbol(graph.lookupSymbol("array")))
            return fail("keepDeclaredSymbols=true no longer protects the aggregate cone");
    }

    {
        Design design;
        Graph &graph = design.createGraph("nested");
        const ValueId a = constant(graph, "a", 4, "4'h1");
        const ValueId b = constant(graph, "b", 4, "4'h2");
        const ValueId c = constant(graph, "c", 4, "4'h3");
        const ValueId d = constant(graph, "d", 4, "4'h4");
        const std::array<ValueId, 2> row0Values{a, b};
        const std::array<ValueId, 2> row1Values{c, d};
        const ValueId row0 = arrayCreate(graph, "row0", row0Values);
        const ValueId row1 = arrayCreate(graph, "row1", row1Values);
        const std::array<ValueId, 2> rows{row0, row1};
        const std::array<int64_t, 1> suffix{2};
        const ValueId array = arrayCreate(graph, "array", rows, suffix);
        const ValueId one = constant(graph, "one", 1, "1'd1");
        const ValueId zero = constant(graph, "zero", 1, "1'd0");
        const std::array<ValueId, 2> indices{one, zero};
        const ValueId read = readElement(graph, "out", array, indices);
        if (!split(graph, design)) return fail("nested grh.arrayCreate read was not split");
        if (graph.opOperands(graph.valueDef(read))[0] != c)
            return fail("multi-index read selected the wrong row-major element");
        if (!dce(design, false)) return fail("nested-array DCE failed");
        if (!graph.findValue("c").valid() || graph.findValue("a").valid() ||
            graph.findValue("b").valid() || graph.findValue("d").valid() ||
            graph.findValue("array").valid())
            return fail("nested-array DCE did not remove unselected members");
    }


    {
        Design design;
        Graph &graph = design.createGraph("recursive_concat_arena_growth");
        std::vector<ValueId> level;
        for (int i = 0; i < 128; ++i)
        {
            const std::string name = "input_" + std::to_string(i);
            const int32_t width = i % 2 == 0 ? 11 : 13;
            const ValueId value = graph.createValue(graph.internSymbol(name), width, false);
            graph.bindInputPort(name, value);
            level.push_back(value);
        }
        int depth = 0;
        while (level.size() > 1)
        {
            std::vector<ValueId> next;
            for (std::size_t i = 0; i < level.size(); i += 2)
            {
                const std::string name = "concat_" + std::to_string(depth) + "_" + std::to_string(i);
                const ValueId value = graph.createValue(graph.internSymbol(name),
                                                        graph.valueWidth(level[i]) + graph.valueWidth(level[i + 1]),
                                                        false);
                const OperationId concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat,
                                                                  graph.internSymbol(name + "_op"));
                graph.addOperand(concat, level[i]);
                graph.addOperand(concat, level[i + 1]);
                graph.addResult(concat, value);
                next.push_back(value);
            }
            level.swap(next);
            ++depth;
        }
        const ValueId packed = level.front();
        const OperationId packedOp = graph.valueDef(packed);
        const ValueId array = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "array", packed,
                                    std::array<int64_t, 1>{3});
        const ValueId one = constant(graph, "one", 2, "2'd1");
        const ValueId out = readElement(graph, "out", array, std::span<const ValueId>(&one, 1));
        // Compact leaves no spare edge capacity. Selecting the middle 512
        // bits crosses both leaf boundaries and recursive concat branches;
        // the first generated view grows the shared operand/result arenas.
        graph.compact();
        const auto originalArena = reinterpret_cast<std::uintptr_t>(graph.opOperands(packedOp).data());
        if (!split(graph, design)) return fail("recursive concat split failed during arena growth");
        if (reinterpret_cast<std::uintptr_t>(graph.opOperands(packedOp).data()) == originalArena)
            return fail("recursive concat fixture did not reallocate the operand arena");
        const OperationId outOp = graph.valueDef(out);
        if (graph.opKind(outOp) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.valueWidth(graph.opOperands(outOp)[0]) != 512)
            return fail("recursive concat split produced the wrong selected width");
    }

    {
        Design design;
        Graph &graph = design.createGraph("partial_selection_cache");
        const std::array<int64_t, 1> shape{4};
        const ValueId input = graph.createValue(graph.internSymbol("input"), 4, false,
                                                 ValueType::Logic, shape);
        graph.bindInputPort("input", input);
        const ValueId base = unary(graph, ::wolvrix::lib::dialect::grh::op::bitNot, "opaque", input, shape);
        const ValueId index = constant(graph, "index", 2, "2'd3");
        const ValueId direct = readElement(graph, "direct", base, std::span<const ValueId>(&index, 1));
        const ValueId alias = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "alias", base, shape);
        const ValueId nested = readElement(graph, "nested", alias, std::span<const ValueId>(&index, 1));

        // The unsupported direct selection runs first. Its whole-width base
        // must not become a cached result for the recursive alias selection.
        if (!split(graph, design)) return fail("partial selection cache fixture failed");
        if (graph.opKind(graph.valueDef(direct)) != ::wolvrix::lib::dialect::grh::op::sliceArray ||
            graph.opKind(graph.valueDef(nested)) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.valueWidth(graph.opOperands(graph.valueDef(nested))[0]) != 1)
            return fail("unsupported partial selection poisoned a recursive selection");
        if (!dce(design, false)) return fail("partial selection cache DCE failed");
    }

    {
        Design design;
        Graph &graph = design.createGraph("dynamic");
        const ValueId a = constant(graph, "a", 8, "8'h10");
        const ValueId b = constant(graph, "b", 8, "8'h11");
        const std::array<ValueId, 2> elements{a, b};
        const ValueId array = arrayCreate(graph, "array", elements);
        const ValueId index = graph.createValue(graph.internSymbol("index"), 1, false);
        graph.bindInputPort("index", index);
        const ValueId read = readElement(graph, "out", array, std::span<const ValueId>(&index, 1));
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const PassManagerResult result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || result.changed ||
            graph.opKind(graph.valueDef(read)) != ::wolvrix::lib::dialect::grh::op::sliceArray)
            return fail("dynamic array read was not left intact");
    }







    {
        Design design;
        Graph &graph = design.createGraph("state_forward_references");
        const ValueId enable = constant(graph, "enable", 1, "1'b1");
        const ValueId clock = constant(graph, "clock", 1, "1'b1");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId data = constant(graph, "data", 8, "8'h5a");
        const LogicalType scalar{ValueType::Logic, 8, false, LogicDomain::FourState, {}};
        const ValueId arrayRead = readState(graph, "array_out", "r", scalar, {&zero, 1});
        const ValueId scalarRead = readState(graph, "scalar_out", "r_1", scalar);
        const std::array indexedOperands{enable, zero, data, clock};
        const OperationId indexed = writeState(graph, "early_write", "r",
            ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, indexedOperands, 9);
        makeState(graph, "r", {ValueType::Logic, 16, false, LogicDomain::FourState, {2}},
                  {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h0201"});
        makeState(graph, "r_1", scalar, {::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h0f"});
        const ValueId next = constant(graph, "next", 16, "16'h0304");
        const std::array wholeOperands{enable, next, clock};
        const OperationId whole = writeState(graph, "late_write", "r",
            ::wolvrix::lib::dialect::grh::op::registerWritePort, wholeOperands, 3);
        if (!split(graph, design)) return fail("state references preceding declarations were not collected");
        if (graph.findOperation("r").valid() || !graph.findOperation("r_0").valid() ||
            !graph.findOperation("r_1").valid() || !graph.findOperation("r_1_0").valid())
            return fail("forward state references changed declaration or collision processing order");
        const auto target = [&](OperationId op) {
            return graph.opAttrRange(op).find("regSymbol")->value().asString();
        };
        if (target(graph.valueDef(arrayRead)) != "r_0" ||
            target(graph.valueDef(scalarRead)) != "r_1_0" || target(indexed) != "r_0" || target(whole) != "r_0")
            return fail("forward array/scalar references were not retargeted to their actual declarations");
        if (graph.opAttrRange(indexed).find("writerOrder")->value().get<int64_t>() != 9 ||
            graph.opAttrRange(whole).find("writerOrder")->value().get<int64_t>() != 3 ||
            ::wolvrix::lib::dialect::grh::stateInitSpec(graph, graph.findOperation("r_1_0")).front().value != "8'h0f")
            return fail("sparse reference collection changed writer order or the colliding scalar initializer");
    }

    for (int referenceKind = 0; referenceKind < 3; ++referenceKind) {
        Design design;
        Graph &graph = design.createGraph("state_unexpected_references");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        readState(graph, "out", "r", {ValueType::Logic, 1, false, LogicDomain::FourState, {}}, {&zero, 1});
        const ValueId data = constant(graph, "data", 1, "1'b0");
        const ValueId ordinary = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "ordinary", data);
        const OperationId reference = graph.valueDef(ordinary);
        if (referenceKind == 0) graph.setAttr(reference, "regSymbol", int64_t{7});
        else graph.setAttr(reference, "regSymbol", std::string(referenceKind == 1 ? "absent" : "r"));
        makeState(graph, "r", {ValueType::Logic, 2, false, LogicDomain::FourState, {2}},
                  {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        PassManager manager;
        auto pass = std::make_unique<SplitStaticArrayPass>();
        const auto* splitPass = pass.get();
        manager.addPass(std::move(pass));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        const bool blocked = referenceKind == 2;
        if (!result.success || diagnostics.hasError() || result.changed == blocked ||
            graph.findOperation("r").valid() != blocked || graph.findOperation("r_0").valid() == blocked ||
            splitPass->stats().stateArraysVisited != 1 || splitPass->stats().stateArraysSplit != (blocked ? 0 : 1) ||
            splitPass->stats().stateArraysUnsupportedSkipped != (blocked ? 1 : 0))
            return fail("sparse collection must ignore nonstring/unknown references and retain unsupported family uses");
    }

    for (const bool nonstring : {false, true}) {
        Design design;
        Graph &graph = design.createGraph("state_invalid_reference");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId out = readState(graph, "out", "r",
            {ValueType::Logic, 1, false, LogicDomain::FourState, {}}, {&zero, 1});
        const OperationId read = graph.valueDef(out);
        if (nonstring) graph.setAttr(read, "regSymbol", int64_t{7});
        else graph.eraseAttr(read, "regSymbol");
        makeState(graph, "r", {ValueType::Logic, 2, false, LogicDomain::FourState, {2}},
                  {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        bool reported = false;
        const std::string_view expected = nonstring ? "Wrong attribute type for regSymbol" :
                                                     "Missing attribute regSymbol";
        for (const auto& message : diagnostics.messages())
            reported = reported || message.message.find(expected) != std::string::npos;
        if (result.success || !diagnostics.hasError() || result.changed || !reported ||
            !graph.findOperation("r").valid() || graph.findOperation("r_0").valid())
            return fail("sparse collection hid an invalid register port instead of retaining its verifier error");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_whole");
        const LogicalType arrayType{ValueType::Logic, 24, false, LogicDomain::FourState, {3}};
        makeState(graph, "r", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "24'h030201"});
        const ValueId enable = constant(graph, "enable", 1, "1'b1");
        const ValueId clock = constant(graph, "clock", 1, "1'b1");
        const ValueId unused = constant(graph, "unused", 8, "8'hff");
        const ValueId update = constant(graph, "update", 8, "8'h5a");
        const ValueId current = readState(
            graph, "current", "r", {ValueType::Logic, 24, false, LogicDomain::FourState, {}}, {}, false);
        const ValueId low = staticSlice(graph, "low", current, 0, 8, true);
        const ValueId one = constant(graph, "one", 32, "32'd1");
        readState(graph, "one_out", "r", {ValueType::Logic, 8, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&one, 1));
        const ValueId next = graph.createValue(graph.internSymbol("next"), 24, false);
        const OperationId concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat, graph.internSymbol("next_op"));
        for (const ValueId value : {unused, update, low}) graph.addOperand(concat, value);
        graph.addResult(concat, next);
        const std::array<ValueId, 3> writeOperands{enable, next, clock};
        const OperationId wholeWrite = writeState(graph, "whole_write", "r", ::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  writeOperands, 7);
        if (!split(graph, design)) return fail("whole state array was not split");
        if (graph.findOperation("r").valid() || !graph.findOperation("r_0").valid() ||
            !graph.findOperation("r_1").valid() || !graph.findOperation("r_2").valid())
            return fail("state members were not created or the aggregate declaration survived");
        const std::string init0 = ::wolvrix::lib::dialect::grh::stateInitSpec(graph, graph.findOperation("r_0")).front().value;
        const std::string init1 = ::wolvrix::lib::dialect::grh::stateInitSpec(graph, graph.findOperation("r_1")).front().value;
        if (init0 != "8'h1" || init1 != "8'h2")
            return fail("state initializer was not sliced by element: " + init0 + ", " + init1);
        if (graph.opKind(graph.valueDef(low)) != ::wolvrix::lib::dialect::grh::op::assign)
            return fail("whole-read static slice was not forwarded to a member");
        const std::string wholeTarget(graph.opAttrRange(wholeWrite).find("regSymbol")->value().asString());
        if (wholeTarget != "r_0" || graph.opKind(wholeWrite) != ::wolvrix::lib::dialect::grh::op::registerWritePort)
            return fail("whole write was not converted to a scalar member write");
        if (!dce(design, false)) return fail("state-split DCE failed");
        if (!graph.findOperation("r_0").valid() || !graph.findOperation("r_1").valid() ||
            graph.findOperation("r_2").valid() || graph.findValue("unused").valid() ||
            graph.findValue("current").valid() || graph.findValue("next").valid())
            return fail("DCE did not remove the unread state member and its whole-value cone");
        for (const OperationId op : graph.operations())
        {
            if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph.opKind(op))) continue;
            const auto target = graph.opAttrRange(op).find("regSymbol");
            if (target && target->value().asString() == "r")
                return fail("a write still targets the removed aggregate state");
        }
    }

    {
        Design design;
        auto &graph = design.createGraph("named_concat_suffix");
        const LogicalType type{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
        makeState(graph, "r", type, {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"});
        const auto index = constant(graph, "index", 1, "1'b0");
        readState(graph, "lane", "r", {ValueType::Logic, 8, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&index, 1));
        const auto current = readState(graph, "current", "r", type, {}, false);
        const auto high = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "high", current);
        const auto padding = constant(graph, "padding", 6, "6'b0");
        const auto packed = graph.createValue(graph.internSymbol("packed"), 22, false);
        const auto concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat);
        graph.addOperand(concat, high);
        graph.addOperand(concat, padding);
        graph.addResult(concat, packed);
        const auto source = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "source", packed);
        const auto result = staticSlice(graph, "out", source, 2, 20, true);
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto sourceNode = graph.addSemanticNode({0, tree.root(), "source", {concat, graph.valueDef(source)},
                                                       {source}});
        const auto slice = graph.valueDef(result);
        const auto resultNode = graph.addSemanticNode({0, tree.root(), "out", {slice}, {result}});
        graph.addSemanticBoundaryUse({sourceNode, resultNode, source, {}, std::numeric_limits<uint32_t>::max(), "data"});
        if (!split(graph, design) || graph.findOperation("r"))
            return fail("state used by named concat did not split");
        if (graph.opKind(slice) != ::wolvrix::lib::dialect::grh::op::sliceStatic || graph.opOperands(slice).front() != source ||
            graph.opAttrRange(slice).find("sliceStart")->value().get<int64_t>() != 2 ||
            graph.opAttrRange(slice).find("sliceEnd")->value().get<int64_t>() != 21)
            return fail("packed state projection erased a named scalar concat suffix");
    }

    {
        Design design;
        auto &graph = design.createGraph("named_narrow_array_member");
        makeState(graph, "state", {ValueType::Logic, 16, false, LogicDomain::FourState, {2}},
                  {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"});
        const auto current = readState(graph, "current", "state",
                                       {ValueType::Logic, 16, false, LogicDomain::FourState, {2}}, {}, false);
        const auto a = staticSlice(graph, "a", current, 0, 8);
        const auto b = graph.createValue(graph.internSymbol("b"), 8, false);
        graph.bindInputPort("b", b);
        const auto source = arrayCreate(graph, "source", std::array{a, b});
        const auto zero = constant(graph, "zero", 1, "1'b0");
        const auto one = constant(graph, "one", 1, "1'b1");
        const auto left = readElement(graph, "left", source, std::array{zero});
        const auto right = readElement(graph, "right", source, std::array{one});
        const auto lowLeft = staticSlice(graph, "lowLeft", left, 0, 7);
        const auto lowRight = staticSlice(graph, "lowRight", right, 0, 7);
        const auto target = arrayCreate(graph, "target", std::array{lowLeft, lowRight});
        const auto out = readElement(graph, "out", target, std::array{one});
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto origin = graph.addSemanticNode({0, tree.root(), "source", {graph.valueDef(source)}, {source}});
        const auto destination = graph.addSemanticNode({0, tree.root(), "target",
            {graph.valueDef(target), graph.valueDef(lowLeft), graph.valueDef(lowRight), graph.valueDef(left),
             graph.valueDef(right)}, {target}});
        for (const auto read : {left, right})
            graph.addSemanticBoundaryUse({origin, destination, source, graph.valueDef(read), 0, "data"});
        const auto output = graph.addSemanticNode({0, tree.root(), "out", {graph.valueDef(out)}, {out}});
        graph.addSemanticBoundaryUse({destination, output, target, graph.valueDef(out), 0, "data"});
        if (!split(graph, design)) return fail("named narrow array members did not split");
        for (unsigned i = 0; i < 2; ++i) {
            const auto member = tree.findNode(tree.root(), "target_" + std::to_string(i));
            const auto upstream = tree.findNode(tree.root(), "source_" + std::to_string(i));
            if (!member || !upstream) return fail("named narrow array member lost its source node");
            const auto slice = graph.valueDef(graph.semanticNodeAnchors(member).front());
            if (graph.opKind(slice) != ::wolvrix::lib::dialect::grh::op::sliceStatic ||
                graph.opOperands(slice).front() != graph.semanticNodeAnchors(upstream).front() ||
                ::wolvrix::lib::transform::singleSemanticRhsPredecessors(graph, std::array{member}) != std::vector{upstream})
                return fail("narrow member slice did not retain its original source boundary");
        }
    }

    {
        Design design;
        auto &graph = design.createGraph("state_named_mux_slice");
        const LogicalType arrayType{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
        makeState(graph, "r", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"});
        const auto current = readState(graph, "current", "r", arrayType, {}, false);
        const auto member = staticSlice(graph, "member", current, 0, 8);
        const auto condition = graph.createValue(graph.internSymbol("condition"), 1, false);
        graph.bindInputPort("condition", condition);
        const auto other = constant(graph, "other", 8, "8'h5a");
        const auto selected = graph.createTemporaryValue(graph.valueLogicalType(member));
        const auto mux = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::mux);
        for (const auto operand : {condition, member, other}) graph.addOperand(mux, operand);
        graph.addResult(mux, selected);
        const auto source = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "source", selected);
        const auto low = staticSlice(graph, "low", source, 0, 4, true);
        const auto slice = graph.valueDef(low);
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto owner = graph.addSemanticNode({0, tree.root(), "source", {mux, graph.valueDef(source)}, {source}});
        const auto consumer = graph.addSemanticNode({0, tree.root(), "low", {slice}, {low}});
        graph.addSemanticBoundaryUse({owner, consumer, source, slice, 0, "data"});
        if (!split(graph, design) || graph.findOperation("r") ||
            graph.opKind(slice) != ::wolvrix::lib::dialect::grh::op::sliceStatic || graph.opOperands(slice).front() != source)
            return fail("state projection crossed a named scalar mux before width narrowing");
    }

    {
        Design design;
        auto &graph = design.createGraph("state_scalar_mux_slice");
        const LogicalType arrayType{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
        makeState(graph, "r", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"});
        const auto current = readState(graph, "current", "r", arrayType, {}, false);
        const auto index = constant(graph, "index", 1, "1'b0");
        const auto member = readElement(graph, "member", current, std::array{index});
        const auto condition = graph.createValue(graph.internSymbol("condition"), 1, false);
        graph.bindInputPort("condition", condition);
        const auto other = constant(graph, "other", 8, "8'h5a");
        const auto selected = graph.createTemporaryValue(graph.valueLogicalType(member));
        const auto mux = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::mux);
        for (const auto operand : {condition, member, other}) graph.addOperand(mux, operand);
        graph.addResult(mux, selected);
        const auto low = staticSlice(graph, "low", selected, 0, 4, true);
        const auto slice = graph.valueDef(low);
        if (!split(graph, design) || graph.findOperation("r"))
            return fail("aggregate read feeding a scalar mux did not split");
        if (!dce(design, false) || graph.opKind(slice) != ::wolvrix::lib::dialect::grh::op::sliceStatic ||
            graph.opOperands(slice).front() != selected || graph.findOperation("r_1"))
            return fail("projection crossed a scalar mux after selecting a state member");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_multidim");
        const LogicalType arrayType{ValueType::Logic, 4, false, LogicDomain::FourState, {2, 2}};
        makeState(graph, "a", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "4'b0000"});
        const ValueId enable = constant(graph, "enable", 1, "1'b1");
        const ValueId clock = constant(graph, "clock", 1, "1'b1");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId one = constant(graph, "one", 32, "32'd1");
        const ValueId current = readState(graph, "current", "a", arrayType, {}, false);
        const std::array<ValueId, 3> writeOperands{enable, current, clock};
        writeState(graph, "hold", "a", ::wolvrix::lib::dialect::grh::op::registerWritePort, writeOperands, 0);
        const std::array<ValueId, 2> indices{one, zero};
        readState(graph, "out", "a", {ValueType::Logic, 1, false, LogicDomain::FourState, {}}, indices);
        if (!split(graph, design)) return fail("multidimensional whole state read was not rebuilt");
        if (!graph.findOperation("a_0_0").valid() || !graph.findOperation("a_1_0").valid() ||
            !graph.findOperation("a_1_1").valid())
            return fail("multidimensional member names are incorrect");
        if (!dce(design, false)) return fail("multidimensional state DCE failed");
        if (graph.findOperation("a_0_0").valid() || graph.findOperation("a_0_1").valid() ||
            !graph.findOperation("a_1_0").valid() || graph.findOperation("a_1_1").valid())
            return fail("multidimensional self-hold did not collapse to the read member");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_degenerate_dimension");
        const LogicalType arrayType{ValueType::Logic, 6, false, LogicDomain::FourState, {1, 3}};
        makeState(graph, "degenerate", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "6'b000000"});
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId one = constant(graph, "one", 32, "32'd1");
        const std::array<ValueId, 2> indices{zero, one};
        readState(graph, "out", "degenerate", {ValueType::Logic, 2, false, LogicDomain::FourState, {}}, indices);
        if (!split(graph, design)) return fail("degenerate-dimension state was not split");
        if (!graph.findOperation("degenerate_0").valid() || !graph.findOperation("degenerate_1").valid() ||
            !graph.findOperation("degenerate_2").valid() || graph.findOperation("degenerate_0_0").valid() ||
            graph.findOperation("degenerate_0_1").valid() || graph.findOperation("degenerate_0_2").valid())
            return fail("degenerate dimensions were not removed from member names");
        if (!dce(design, false)) return fail("degenerate-dimension DCE failed");
        if (graph.findOperation("degenerate_0").valid() || !graph.findOperation("degenerate_1").valid() ||
            graph.findOperation("degenerate_2").valid())
            return fail("degenerate-dimension DCE retained the wrong state elements");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_singleton");
        makeState(graph, "single", {ValueType::Logic, 1, false, LogicDomain::FourState, {1}},
                  {::wolvrix::lib::dialect::grh::InitKind::Constant, "1'b0"});
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        readState(graph, "out", "single", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&zero, 1));
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const PassManagerResult result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || result.changed || !graph.findOperation("single").valid() ||
            graph.findOperation("single_0").valid())
            return fail("singleton state was needlessly renamed or split");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_memory");
        const OperationId memory = makeState(graph, "mem", {ValueType::Logic, 2, false, LogicDomain::FourState, {1, 2}},
                                             {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        graph.setAttr(memory, "firrtl.memory", "ram");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId one = constant(graph, "one", 32, "32'd1");
        const std::array<ValueId, 2> indices{zero, one};
        readState(graph, "out", "mem", {ValueType::Logic, 1, false, LogicDomain::FourState, {}}, indices);
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        PassDiagnostics diagnostics;
        const PassManagerResult result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || result.changed || !graph.findOperation("mem").valid() ||
            graph.findOperation("mem_0").valid() || graph.findOperation("mem_0_0").valid())
            return fail("memory was incorrectly split as an ordinary state array");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_cross_family_fallback");
        const LogicalType arrayType{ValueType::Logic, 2, false, LogicDomain::FourState, {2}};
        makeState(graph, "dst", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        makeState(graph, "src", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        const ValueId enable = constant(graph, "enable", 1, "1'b1");
        const ValueId clock = constant(graph, "clock", 1, "1'b1");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        readState(graph, "out", "dst", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&zero, 1));
        const ValueId current = readState(graph, "current", "src", arrayType, {}, false);
        const std::array<ValueId, 3> writeOperands{enable, current, clock};
        writeState(graph, "write", "dst", ::wolvrix::lib::dialect::grh::op::registerWritePort, writeOperands, 0);
        staticSlice(graph, "low", current, 0, 1, true);
        if (!split(graph, design)) return fail("cross-family fallback produced an invalid rewrite");
        if (!dce(design, false)) return fail("cross-family fallback DCE failed");
        if (!graph.findOperation("dst_0").valid() || graph.findOperation("dst_1").valid() ||
            !graph.findOperation("src_0").valid() || graph.findOperation("src_1").valid())
            return fail("cross-family fallback retained the wrong state members");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_member_group");
        const LogicalType arrayType{ValueType::Logic, 4, false, LogicDomain::FourState, {4}};
        makeState(graph, "grouped", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "4'b0000"});
        const ValueId current = readState(graph, "current", "grouped", arrayType, {}, false);
        const ValueId middle = staticSlice(graph, "middle", current, 1, 2, true);
        if (!split(graph, design)) return fail("member-group slice was not split");
        ValueId view = graph.opOperands(graph.valueDef(middle))[0];
        if (graph.opKind(graph.valueDef(view)) == ::wolvrix::lib::dialect::grh::op::assign)
            view = graph.opOperands(graph.valueDef(view))[0];
        const OperationId create = graph.valueDef(view);
        if (graph.opKind(create) != ::wolvrix::lib::dialect::grh::op::arrayCreate || graph.opOperands(create).size() != 2)
            return fail("member-group slice did not become a two-element array view");
        const std::array<std::string_view, 2> expectedMembers{"grouped_1", "grouped_2"};
        for (std::size_t i = 0; i < expectedMembers.size(); ++i)
        {
            const OperationId read = graph.valueDef(graph.opOperands(create)[i]);
            const auto target = graph.opAttrRange(read).find("regSymbol");
            if (!target || target->value().asString() != expectedMembers[i])
                return fail("member-group slice selected the wrong state elements");
        }
        if (!dce(design, false)) return fail("member-group DCE failed");
        if (graph.findOperation("grouped_0").valid() || !graph.findOperation("grouped_1").valid() ||
            !graph.findOperation("grouped_2").valid() || graph.findOperation("grouped_3").valid())
            return fail("member-group DCE retained the wrong state elements");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_nested_view_slices");
        const LogicalType arrayType{ValueType::Logic, 4, false, LogicDomain::FourState, {4}};
        makeState(graph, "nested", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "4'b0000"});
        const ValueId high = constant(graph, "high", 1, "1'b0");
        const ValueId current = readState(graph, "current", "nested", arrayType, {}, false);
        const ValueId packed = graph.createValue(graph.internSymbol("packed"), 5, false);
        const OperationId concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat,
                                                         graph.internSymbol("packed_op"));
        graph.addOperand(concat, high);
        graph.addOperand(concat, current);
        graph.addResult(concat, packed);
        const ValueId middle = staticSlice(graph, "middle", packed, 1, 2);
        staticSlice(graph, "out", middle, 1, 1, true);
        if (!split(graph, design)) return fail("nested view slices were not split");
        if (!dce(design, false)) return fail("nested view DCE failed");
        if (graph.findOperation("nested_0").valid() || graph.findOperation("nested_1").valid() ||
            !graph.findOperation("nested_2").valid() || graph.findOperation("nested_3").valid())
            return fail("nested view DCE retained the wrong state elements");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_cross_concat_slice");
        const LogicalType arrayType{ValueType::Logic, 4, false, LogicDomain::FourState, {4}};
        makeState(graph, "cross", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "4'b0000"});
        const ValueId high = constant(graph, "high", 1, "1'b0");
        const ValueId low = constant(graph, "low", 1, "1'b0");
        const ValueId current = readState(graph, "current", "cross", arrayType, {}, false);
        const ValueId packed = graph.createValue(graph.internSymbol("packed"), 6, false);
        const OperationId concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat,
                                                         graph.internSymbol("packed_op"));
        graph.addOperand(concat, high);
        graph.addOperand(concat, current);
        graph.addOperand(concat, low);
        graph.addResult(concat, packed);
        staticSlice(graph, "out", packed, 0, 3, true);
        if (!split(graph, design)) return fail("cross-concat slice was not split");
        if (!dce(design, false)) return fail("cross-concat DCE failed");
        if (!graph.findOperation("cross_0").valid() || !graph.findOperation("cross_1").valid() ||
            graph.findOperation("cross_2").valid() || graph.findOperation("cross_3").valid())
            return fail("cross-concat DCE retained the wrong state elements");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_writes");
        const LogicalType arrayType{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
        makeState(graph, "m", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Fill, "8'h00"});
        const ValueId enable = constant(graph, "enable", 1, "1'b1");
        const ValueId clock = constant(graph, "clock", 1, "1'b1");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId one = constant(graph, "one", 32, "32'd1");
        const ValueId data0 = constant(graph, "data0", 8, "8'h12");
        const ValueId data1 = constant(graph, "data1", 8, "8'h34");
        const ValueId mask0 = constant(graph, "mask0", 8, "8'hff");
        const ValueId mask1 = constant(graph, "mask1", 8, "8'h0f");
        const ValueId next = constant(graph, "next", 16, "16'habcd");
        const ValueId mask = constant(graph, "mask", 16, "16'hff00");
        const std::array<ValueId, 4> firstOperands{enable, zero, data0, clock};
        writeState(graph, "first", "m", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, firstOperands, 3);
        const std::array<ValueId, 5> secondOperands{enable, one, data1, mask1, clock};
        const OperationId maskedElement = writeState(graph, "second", "m",
                                                     ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
                                                     secondOperands, 4);
        const std::array<ValueId, 4> wholeOperands{enable, next, mask, clock};
        const OperationId wholeMask = writeState(graph, "whole", "m", ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort,
                                                 wholeOperands, 5);
        readState(graph, "out0", "m", {ValueType::Logic, 8, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&zero, 1));
        readState(graph, "out1", "m", {ValueType::Logic, 8, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&one, 1));
        if (!split(graph, design)) return fail("mixed state writes prevented state splitting");
        if (graph.opKind(maskedElement) != ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort ||
            graph.opOperands(maskedElement).size() != 4 ||
            graph.opAttrRange(maskedElement).find("regSymbol")->value().asString() != "m_1")
            return fail("masked array write did not become a scalar member write");
        if (graph.opKind(wholeMask) != ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort ||
            graph.opAttrRange(wholeMask).find("regSymbol")->value().asString() != "m_0")
            return fail("whole mask write was not assigned to member zero");
        for (const OperationId op : graph.operations())
        {
            const auto target = graph.opAttrRange(op).find("regSymbol");
            if (!target) continue;
            const std::string_view name = target->value().asString();
            if (name != "m_0" && name != "m_1") continue;
            const OperationKind kind = graph.opKind(op);
            if (kind == ::wolvrix::lib::dialect::grh::op::registerReadPort) continue;
            if (kind != ::wolvrix::lib::dialect::grh::op::registerWritePort && kind != ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort)
                return fail("an array or fill write survived state memberization");
            if (kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort &&
                (graph.valueWidth(graph.opOperands(op)[1]) != 8 ||
                 graph.valueWidth(graph.opOperands(op)[2]) != 8))
                return fail("whole mask write data or mask was not sliced to member width");
        }
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_fill");
        const LogicalType arrayType{ValueType::Logic, 2, false, LogicDomain::FourState, {2}};
        makeState(graph, "f", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        const ValueId enable = constant(graph, "enable", 1, "1'b1");
        const ValueId clock = constant(graph, "clock", 1, "1'b1");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId data = constant(graph, "data", 1, "1'b1");
        const std::array<ValueId, 3> fillOperands{enable, data, clock};
        const OperationId fill = writeState(graph, "fill", "f", ::wolvrix::lib::dialect::grh::op::registerFillPort,
                                            fillOperands, 1);
        readState(graph, "out", "f", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&zero, 1));
        if (!split(graph, design)) return fail("fill write prevented state splitting");
        if (graph.opKind(fill) != ::wolvrix::lib::dialect::grh::op::registerWritePort ||
            graph.opAttrRange(fill).find("regSymbol")->value().asString() != "f_0")
            return fail("fill was not converted to per-member ordinary writes");
        if (!dce(design, false)) return fail("fill-state DCE failed");
        if (!graph.findOperation("f_0").valid() || graph.findOperation("f_1").valid())
            return fail("DCE did not remove the unread fill member");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_deep_selection");
        const LogicalType arrayType{ValueType::Logic, 2, false, LogicDomain::FourState, {2}};
        makeState(graph, "deep", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        const ValueId enable = constant(graph, "enable", 1, "1'b1");
        const ValueId clock = constant(graph, "clock", 1, "1'b1");
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId element0 = constant(graph, "element0", 1, "1'b0");
        const ValueId element1 = constant(graph, "element1", 1, "1'b1");
        const std::array<ValueId, 2> elements{element0, element1};
        ValueId next = arrayCreate(graph, "packed", elements);
        for (int i = 0; i < 80; ++i)
            next = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "alias" + std::to_string(i), next);
        const std::array<ValueId, 3> writeOperands{enable, next, clock};
        const OperationId write = writeState(graph, "write", "deep", ::wolvrix::lib::dialect::grh::op::registerWritePort,
                                             writeOperands, 0);
        readState(graph, "out", "deep", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&zero, 1));
        if (!split(graph, design)) return fail("deep state next-value chain was not split");
        const ValueId selected = graph.opOperands(write)[1];
        if (selected == next || (graph.opKind(graph.valueDef(selected)) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                                 graph.opOperands(graph.valueDef(selected))[0] == next))
            return fail("deep next-value chain fell back to a whole-value slice");
        if (selected != element0) return fail("deep next-value chain selected the wrong member");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_run_created_fallback");
        const LogicalType arrayType{ValueType::Logic, 4, false, LogicDomain::FourState, {2, 2}};
        makeState(graph, "queued", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "4'b0000"});
        const ValueId current = readState(graph, "current", "queued", arrayType, {}, false);
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        const ValueId high = constant(graph, "high", 1, "1'b0");
        const ValueId element = graph.createValue(
            graph.internSymbol("element"), {ValueType::Logic, 2, false, LogicDomain::FourState, {2}});
        const ValueId packed = graph.createValue(graph.internSymbol("packed"), 3, false);
        const ValueId out = staticSlice(graph, "out", packed, 0, 1, true);
        const OperationId concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat, graph.internSymbol("packed_op"));
        graph.addOperand(concat, high);
        graph.addOperand(concat, element);
        graph.addResult(concat, packed);
        const OperationId indexed = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray,
                                                          graph.internSymbol("element_op"));
        graph.addOperand(indexed, current);
        graph.addOperand(indexed, zero);
        graph.addResult(indexed, element);
        if (!split(graph, design)) return fail("run-created static fallback was not rewritten");
        const OperationId outDef = graph.valueDef(out);
        if (graph.opKind(outDef) != ::wolvrix::lib::dialect::grh::op::assign || graph.opOperands(outDef).size() != 1)
            return fail("run-created static fallback did not become an element assignment");
        ValueId selected = graph.opOperands(outDef)[0];
        OperationId selectedDef = graph.valueDef(selected);
        for (int depth = 0; depth < 4 && selectedDef.valid() &&
             (graph.opKind(selectedDef) == ::wolvrix::lib::dialect::grh::op::assign ||
              graph.opKind(selectedDef) == ::wolvrix::lib::dialect::grh::op::sliceStatic) &&
             graph.opOperands(selectedDef).size() == 1; ++depth)
        {
            selected = graph.opOperands(selectedDef)[0];
            selectedDef = graph.valueDef(selected);
        }
        const auto target = graph.opAttrRange(selectedDef).find("regSymbol");
        if (graph.opKind(selectedDef) != ::wolvrix::lib::dialect::grh::op::registerReadPort || !target ||
            target->value().asString() != "queued_0_0")
            return fail("run-created static fallback did not resolve to the first row member");
        if (!dce(design, false)) return fail("run-created static fallback DCE failed");
        if (!graph.findOperation("queued_0_0").valid() || graph.findOperation("queued_0_1").valid() ||
            graph.findOperation("queued_1_0").valid() || graph.findOperation("queued_1_1").valid() ||
            graph.findValue("high").valid())
            return fail("run-created static fallback retained unread members or concat inputs");
    }


    {
        Design design;
        Graph &graph = design.createGraph("state_symbol_collision");
        makeState(graph, "r", {ValueType::Logic, 3, false, LogicDomain::FourState, {3}},
                  {::wolvrix::lib::dialect::grh::InitKind::Constant, "3'b000"});
        const OperationId other = makeState(graph, "r_2", {ValueType::Logic, 2, false, LogicDomain::FourState, {2}},
                                            {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        graph.addDeclaredSymbol(graph.operationSymbol(other));
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        readState(graph, "first_out", "r", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&zero, 1));
        const ValueId secondRead = readState(
            graph, "second_out", "r_2", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
            std::span<const ValueId>(&zero, 1));
        const ValueId enable = constant(graph, "enable", 1, "1'b1");
        const ValueId clock = constant(graph, "clock", 1, "1'b1");
        const ValueId next = constant(graph, "next", 2, "2'b01");
        const std::array<ValueId, 3> writeOperands{enable, next, clock};
        const OperationId otherWrite = writeState(graph, "other_write", "r_2",
                                                  ::wolvrix::lib::dialect::grh::op::registerWritePort, writeOperands, 0);
        if (!split(graph, design)) return fail("state symbol collision prevented all splitting");
        if (!graph.findOperation("r_0").valid() || !graph.findOperation("r_1").valid() ||
            !graph.findOperation("r_2").valid() || graph.findOperation("r_2_0").valid() ||
            !graph.findOperation("r_2_0_0").valid() || !graph.findOperation("r_2_0_1").valid())
            return fail("colliding state declarations were not renamed and split correctly");
        if (graph.opAttrRange(graph.valueDef(secondRead)).find("regSymbol")->value().asString() != "r_2_0_0" ||
            graph.opAttrRange(otherWrite).find("regSymbol")->value().asString() != "r_2_0_0")
            return fail("state symbol rename did not update register references");
        if (!graph.isDeclaredSymbol(graph.lookupSymbol("r_2_0_0")) ||
            !graph.isDeclaredSymbol(graph.lookupSymbol("r_2_0_1")))
            return fail("state symbol rename did not preserve declared symbols");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_value_collision");
        const ValueId existing = constant(graph, "v_0", 1, "1'b1");
        makeState(graph, "v", {ValueType::Logic, 2, false, LogicDomain::FourState, {2}},
                  {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        readState(graph, "out", "v", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&zero, 1));
        if (!split(graph, design)) return fail("value symbol collision prevented state splitting");
        if (!graph.findOperation("v_0").valid() || !graph.findValue("v_0_0").valid() ||
            graph.findValue("v_0").valid() || graph.valueDef(existing) != graph.valueDef(graph.findValue("v_0_0")))
            return fail("value symbol collision was not renamed without changing its definition");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_prefix_ranges");
        const LogicalType type{ValueType::Logic, 48, false, LogicDomain::FourState, {2, 2, 3}};
        const LogicalType rowType{ValueType::Logic, 24, false, LogicDomain::FourState, {2, 3}};
        const LogicalType scalarType{ValueType::Logic, 4, false, LogicDomain::FourState, {}};
        makeState(graph, "r", type, {::wolvrix::lib::dialect::grh::InitKind::Fill, "4'h0"});
        const auto enable = constant(graph, "enable", 1, "1'b1");
        const auto clock = constant(graph, "clock", 1, "1'b0");
        const auto reset = constant(graph, "reset", 1, "1'b0");
        const auto one = constant(graph, "one", 32, "32'd1");
        const auto two = constant(graph, "two", 32, "32'd2");
        const auto data = graph.createValue(graph.internSymbol("data"), rowType);
        const auto mask = graph.createValue(graph.internSymbol("mask"), rowType);
        graph.bindInputPort("data", data);
        graph.bindInputPort("mask", mask);
        const auto prefix = writeState(graph, "prefix", "r", ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
            std::array{enable, one, data, mask, clock, reset}, 3);
        graph.setAttr(prefix, "eventEdge", std::vector<std::string>{"posedge", "negedge"});
        const auto overrideData = constant(graph, "override_data", 4, "4'ha");
        const auto override = writeState(graph, "override", "r", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
            std::array{enable, one, one, two, overrideData, clock}, 9);
        const auto row = readState(graph, "row", "r", rowType, std::span<const ValueId>(&one, 1));
        const auto last = readState(graph, "last", "r", scalarType, std::array{one, one, two});
        if (!split(graph, design)) return fail("static multidimensional prefix ports were not split");
        if (graph.findOperation("r") || graph.valueLogicalType(row) != rowType ||
            graph.opKind(graph.valueDef(last)) != ::wolvrix::lib::dialect::grh::op::registerReadPort ||
            graph.opAttrRange(override).find("regSymbol")->value().asString() != "r_1_1_2")
            return fail("prefix ports changed result shape or global member coordinates");
        std::map<std::string, int> targets;
        std::size_t memberReads = 0;
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if (kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort ||
                kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort ||
                kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort)
                return fail("a static prefix array port survived state memberization");
            if (kind == ::wolvrix::lib::dialect::grh::op::registerReadPort) {
                const std::string target(graph.opAttrRange(op).find("regSymbol")->value().asString());
                if (!target.starts_with("r_1_")) return fail("prefix read selected another row");
                ++memberReads;
            }
            if (kind != ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort) continue;
            const auto operands = graph.opOperands(op);
            const auto edges = graph.opAttrRange(op).find("eventEdge")->value().get<std::vector<std::string>>();
            if (operands.size() != 5 || operands[0] != enable || operands[3] != clock || operands[4] != reset ||
                graph.valueWidth(operands[1]) != 4 || graph.valueWidth(operands[2]) != 4 ||
                graph.opAttrRange(op).find("writerOrder")->value().get<int64_t>() != 3 ||
                !edges || edges->size() != 2 || (*edges)[0] != "posedge" || (*edges)[1] != "negedge")
                return fail("prefix mask projection lost enable, event, order, or scalar geometry");
            ++targets[std::string(graph.opAttrRange(op).find("regSymbol")->value().asString())];
        }
        if (memberReads != 7 || targets.size() != 6 ||
            graph.opAttrRange(override).find("writerOrder")->value().get<int64_t>() != 9)
            return fail("prefix range did not create each member read/write exactly once");
        for (int rowIndex = 0; rowIndex < 2; ++rowIndex)
            for (int column = 0; column < 3; ++column)
                if (targets["r_1_" + std::to_string(rowIndex) + "_" + std::to_string(column)] != 1)
                    return fail("prefix writer range contains missing or duplicate members");
    }

    {
        Design design;
        auto &graph = design.createGraph("state_prefix_bindings");
        const LogicalType type{ValueType::Logic, 12, false, LogicDomain::FourState, {2, 1, 3}};
        const LogicalType rowType{ValueType::Logic, 6, false, LogicDomain::FourState, {1, 3}};
        const auto declaration = makeState(graph, "r", type, {::wolvrix::lib::dialect::grh::InitKind::Fill, "2'h0"});
        const auto one = constant(graph, "one", 1, "1'b1");
        const auto clock = constant(graph, "clock", 1, "1'b0");
        const auto current = readState(graph, "current", "r", type, {}, false);
        const auto row = readState(graph, "row", "r", rowType, std::span<const ValueId>(&one, 1));
        const auto data = graph.createValue(graph.internSymbol("data"), rowType);
        graph.bindInputPort("data", data);
        const auto writer = writeState(graph, "writer", "r", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
            std::array{one, one, data, clock}, 5);
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "state_prefix_bindings");
        const auto currentOwner = tree.addNode(tree.root(), "r");
        const auto nextOwner = tree.addNode(tree.root(), "r$NEXT");
        const auto rowOwner = tree.addNode(tree.root(), "row");
        for (const auto op : {declaration, graph.valueDef(current)})
            graph.setOpSemanticIds(op, std::span<const SemanticId>(&currentOwner, 1));
        graph.setValueSemanticIds(current, std::span<const SemanticId>(&currentOwner, 1));
        graph.setOpSemanticIds(graph.valueDef(row), std::span<const SemanticId>(&rowOwner, 1));
        graph.setValueSemanticIds(row, std::span<const SemanticId>(&rowOwner, 1));
        graph.setOpSemanticIds(writer, std::span<const SemanticId>(&nextOwner, 1));
        SemanticBinding binding;
        binding.semantic = currentOwner;
        binding.role = SemanticBindingRole::RegisterCurrent;
        binding.value = row;
        binding.operation = graph.valueDef(row);
        binding.projection = {1, -1, -1};
        binding.shape = {2, 1, 3};
        binding.shapeFieldDepths = {0, 0, 0};
        binding.sourceWidth = 2;
        graph.addSemanticBinding(binding);
        binding.semantic = nextOwner;
        binding.role = SemanticBindingRole::RegisterNext;
        binding.value = data;
        binding.operation = writer;
        graph.addSemanticBinding(binding);
        if (!split(graph, design) || tree.contains(currentOwner) || tree.contains(nextOwner)) {
            std::cerr << "[split-static-array-tests] prefix binding state=" << bool(graph.findOperation("r"))
                      << " current=" << tree.contains(currentOwner) << " next=" << tree.contains(nextOwner) << '\n';
            return fail("prefix bindings prevented current/next memberization");
        }
        std::map<std::string, int> currentBindings, nextBindings;
        for (const auto &member : graph.semanticBindings()) {
            if (member.role != SemanticBindingRole::RegisterCurrent && member.role != SemanticBindingRole::RegisterNext)
                continue;
            if (!tree.contains(member.semantic) || graph.valueWidth(member.value) != 2 ||
                member.projection.size() != 3 || member.projection[0] != 1 || member.projection[1] != 0 ||
                member.projection[2] < 0 || member.projection[2] > 2)
                return fail("prefix binding lost fixed axes, singleton geometry, or scalar member identity");
            auto &seen = member.role == SemanticBindingRole::RegisterCurrent ? currentBindings : nextBindings;
            ++seen[std::string(tree.name(member.semantic))];
        }
        if (currentBindings.size() != 3 || nextBindings.size() != 3)
            return fail("prefix scalar bindings disappeared when the original Node retired");
        for (int column = 0; column < 3; ++column)
            if (currentBindings["r_1_" + std::to_string(column)] != 1 ||
                nextBindings["r$NEXT_1_" + std::to_string(column)] != 1)
                return fail("prefix bindings were attached to a different state member");
    }

    for (const bool statePayload : {false, true}) {
        Design design;
        auto &graph = design.createGraph(statePayload ? "state_retained_payload" : "state_dynamic_payload");
        const LogicalType type{ValueType::Logic, 16, false, LogicDomain::FourState, {2, 2}};
        const LogicalType rowType{ValueType::Logic, 8, false, LogicDomain::FourState, {2}};
        const LogicalType scalarType{ValueType::Logic, 4, false, LogicDomain::FourState, {}};
        const auto input = [&](const std::string &name, const LogicalType &inputType) {
            const auto value = graph.createValue(graph.internSymbol(name), inputType);
            graph.bindInputPort(name, value);
            return value;
        };
        const auto data = input("data", type);
        const auto mask = input("mask", type);
        const auto row = input("row", rowType);
        const auto enable = input("enable", {ValueType::Logic, 1, false, LogicDomain::FourState, {}});
        const auto index = input("index", {ValueType::Logic, 2, false, LogicDomain::FourState, {}});
        const auto clock = input("clock", {ValueType::Logic, 1, false, LogicDomain::FourState, {}});
        const auto reset = input("reset", {ValueType::Logic, 1, false, LogicDomain::FourState, {}});
        const auto overrideEnable = input("override_enable", {ValueType::Logic, 1, false, LogicDomain::FourState, {}});
        const auto overrideData = input("override_data", scalarType);
        const auto zero = constant(graph, "zero", 2, "2'd0");
        const auto one = constant(graph, "one", 2, "2'd1");
        const auto always = constant(graph, "always", 1, "1'b1");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto own = [&](OperationId operation, ValueId value, SemanticId owner) {
            if (operation) graph.setOpSemanticIds(operation, std::span<const SemanticId>(&owner, 1));
            if (value) graph.setValueSemanticIds(value, std::span<const SemanticId>(&owner, 1));
        };
        const auto declaration = makeState(graph, "r", type, {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"});
        const auto current = readState(graph, "current", "r", type, {}, false);
        const auto currentOwner = tree.addNode(tree.root(), "r");
        const auto nextOwner = tree.addNode(tree.root(), "r$NEXT");
        own(declaration, {}, currentOwner);
        own(graph.valueDef(current), current, currentOwner);
        ValueId payload;
        SemanticId sourceOwner = 0;
        if (statePayload) {
            const auto source = makeState(graph, "source", type, {::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h6789"});
            const auto sourceValue = readState(graph, "source_current", "source", type, {}, false);
            sourceOwner = tree.addNode(tree.root(), "source");
            const auto sourceNext = tree.addNode(tree.root(), "source$NEXT");
            own(source, {}, sourceOwner);
            own(graph.valueDef(sourceValue), sourceValue, sourceOwner);
            const auto dynamicRead = readState(graph, "source_dynamic", "source", scalarType,
                std::array{index, zero});
            own(graph.valueDef(dynamicRead), dynamicRead, tree.addNode(tree.root(), "source_dynamic"));
            const auto sourceWriter = writeState(graph, "source_writer", "source", ::wolvrix::lib::dialect::grh::op::registerWritePort,
                std::array{enable, data, clock}, 0);
            own(sourceWriter, {}, sourceNext);
            payload = unary(graph, ::wolvrix::lib::dialect::grh::op::assign, "payload", sourceValue, type.shape);
        } else {
            payload = graph.createValue(graph.internSymbol("payload"), type);
            const auto update = graph.createOperation(::wolvrix::lib::dialect::grh::op::combArrayUpdate, graph.internSymbol("payload_op"));
            for (const auto operand : {data, enable, index, row}) graph.addOperand(update, operand);
            graph.addResult(update, payload);
            graph.setAttr(update, "indexCounts", std::vector<int64_t>{1});
        }
        const auto payloadOwner = tree.addNode(tree.root(), "payload");
        const auto maskOwner = tree.addNode(tree.root(), "mask");
        own(graph.valueDef(payload), payload, payloadOwner);
        own({}, mask, maskOwner);
        const auto hold = writeState(graph, "hold", "r", ::wolvrix::lib::dialect::grh::op::registerWritePort,
            std::array{always, current, clock}, 0);
        const auto writer = writeState(graph, "writer", "r", ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort,
            std::array{enable, payload, mask, clock, reset}, 3);
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge", "negedge"});
        const auto override = writeState(graph, "override", "r", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
            std::array{overrideEnable, one, zero, overrideData, clock}, 9);
        for (const auto op : {hold, writer, override}) own(op, {}, nextOwner);
        for (int rowIndex = 0; rowIndex < 2; ++rowIndex)
            for (int column = 0; column < 2; ++column) {
                const auto name = "out_" + std::to_string(rowIndex) + "_" + std::to_string(column);
                const auto value = readState(graph, name, "r", scalarType,
                    std::array{rowIndex ? one : zero, column ? one : zero});
                own(graph.valueDef(value), value, tree.addNode(tree.root(), name));
            }
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = std::filesystem::path("artifacts") / graph.symbol();
        options.pass = "split-static-array";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        if (!split(graph, design) || graph.findOperation("r") || tree.contains(currentOwner) ||
            tree.contains(nextOwner) || !tree.contains(payloadOwner) || !tree.contains(maskOwner) ||
            (statePayload && (!graph.findOperation("source") || !tree.contains(sourceOwner))) ||
            (!statePayload && graph.opKind(graph.valueDef(payload)) != ::wolvrix::lib::dialect::grh::op::combArrayUpdate))
            return fail("retained whole payload prevented state splitting or lost its source boundary");
        std::size_t projectedWriters = 0;
        std::size_t updates = 0;
        for (const auto op : graph.operations()) {
            if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) ++updates;
            if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort) continue;
            ++projectedWriters;
            const auto operands = graph.opOperands(op);
            const auto target = graph.opAttrRange(op).find("regSymbol")->value().asString();
            const int64_t element = (target[target.size() - 3] - '0') * 2 + target.back() - '0';
            for (const auto &[selected, base] : {std::pair{operands[1], payload}, std::pair{operands[2], mask}}) {
                const auto slice = graph.valueDef(selected);
                if (graph.opKind(slice) != ::wolvrix::lib::dialect::grh::op::sliceStatic || graph.opOperands(slice)[0] != base ||
                    graph.valueWidth(selected) != 4 ||
                    graph.opAttrRange(slice).find("sliceStart")->value().get<int64_t>() != element * 4)
                    return fail("state writer bypassed a retained payload/mask or selected the wrong member");
            }
            if (operands.size() != 5 || operands[0] != enable || operands[3] != clock || operands[4] != reset ||
                graph.opAttrRange(op).find("writerOrder")->value().get<int64_t>() != 3)
                return fail("retained whole payload projection lost event or writer metadata");
        }
        if (projectedWriters != 4 || updates != (statePayload ? 0 : 1))
            return fail("whole payload projection duplicated an update or omitted a scalar writer");
        exchange.finish("after-split");
        if (contents(options.directory / "evolution.tsv").find("unsplit_state_payload") != std::string::npos)
            return fail("static state projection still emitted the retired payload eligibility restriction");
    }

    for (const bool dynamicRead : {false, true}) {
        Design design;
        Graph &graph = design.createGraph(dynamicRead ? "state_dynamic_prefix_read" : "state_dynamic_prefix_write");
        const LogicalType type{ValueType::Logic, 12, false, LogicDomain::FourState, {2, 3}};
        const LogicalType rowType{ValueType::Logic, 6, false, LogicDomain::FourState, {3}};
        const auto declaration = makeState(graph, "d", type, {::wolvrix::lib::dialect::grh::InitKind::Fill, "2'h0"});
        const auto index = graph.createValue(graph.internSymbol("index"), 1, false);
        graph.bindInputPort("index", index);
        const auto zero = constant(graph, "zero", 1, "1'b0");
        const auto enable = constant(graph, "enable", 1, "1'b1");
        const auto clock = constant(graph, "clock", 1, "1'b0");
        const auto data = graph.createValue(graph.internSymbol("data"), rowType);
        graph.bindInputPort("data", data);
        const auto selected = dynamicRead ? index : zero;
        readState(graph, "row", "d", rowType, std::span<const ValueId>(&selected, 1));
        const auto current = readState(graph, "current", "d", type, {}, false);
        const auto writer = writeState(graph, "writer", "d", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
            std::array{enable, dynamicRead ? zero : index, data, clock}, 4);
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto currentOwner = tree.addNode(tree.root(), "d");
        const auto nextOwner = tree.addNode(tree.root(), "d$NEXT");
        graph.setOpSemanticIds(declaration, std::span<const SemanticId>(&currentOwner, 1));
        graph.setOpSemanticIds(graph.valueDef(current), std::span<const SemanticId>(&currentOwner, 1));
        graph.setValueSemanticIds(current, std::span<const SemanticId>(&currentOwner, 1));
        graph.setOpSemanticIds(writer, std::span<const SemanticId>(&nextOwner, 1));
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = std::filesystem::path("artifacts") / graph.symbol();
        options.pass = "split-static-array";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !graph.findOperation("d") ||
            !tree.contains(currentOwner) || !tree.contains(nextOwner) || !graph.valueSemanticIds(data).empty())
            return fail("dynamic prefix port changed state identities or invented a complete next-value anchor");
        exchange.finish("after-split");
        const auto journal = contents(options.directory / "evolution.tsv");
        for (const auto owner : {currentOwner, nextOwner})
            if (journal.find("\tdynamic_state_index\tnode\tbefore\t" + std::to_string(owner) + "\t") == std::string::npos)
                return fail("dynamic prefix failure must record both current and next Node decisions");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_dynamic");
        const LogicalType arrayType{ValueType::Logic, 2, false, LogicDomain::FourState, {2}};
        makeState(graph, "d", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        const ValueId index = graph.createValue(graph.internSymbol("index"), 1, false);
        graph.bindInputPort("index", index);
        readState(graph, "out", "d", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&index, 1));
        PassManager manager;
        manager.addPass(std::make_unique<SplitStaticArrayPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const PassManagerResult result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || result.changed || !graph.findOperation("d").valid() ||
            graph.findOperation("d_0").valid())
            return fail("dynamic state array was not left intact");
    }

    {
        Design design;
        Graph &graph = design.createGraph("state_declared");
        const LogicalType arrayType{ValueType::Logic, 2, false, LogicDomain::FourState, {2}};
        const OperationId state = makeState(graph, "p", arrayType, {::wolvrix::lib::dialect::grh::InitKind::Constant, "2'b00"});
        graph.addDeclaredSymbol(graph.operationSymbol(state));
        const ValueId zero = constant(graph, "zero", 32, "32'd0");
        readState(graph, "out", "p", {ValueType::Logic, 1, false, LogicDomain::FourState, {}},
                  std::span<const ValueId>(&zero, 1));
        {
            PassManager manager;
            manager.options().keepDeclaredSymbols = true;
            manager.addPass(std::make_unique<SplitStaticArrayPass>());
            PassDiagnostics diagnostics;
            const PassManagerResult result = manager.run(design, diagnostics);
            if (!result.success || diagnostics.hasError() || result.changed)
                return fail("explicit declaration protection did not skip state replacement");
        }
        if (!split(graph, design, false)) return fail("declared state was not split by the default policy");
        if (!dce(design, true)) return fail("member declaration protection DCE failed");
        if (!graph.isDeclaredSymbol(graph.lookupSymbol("p_0")) ||
            !graph.isDeclaredSymbol(graph.lookupSymbol("p_1")) ||
            graph.isDeclaredSymbol(graph.lookupSymbol("p")))
            return fail("declared symbols were not transferred to state members");
    }

    {
        std::string error;
        if (!makePass("split-static-array", {}, error)) return fail("pass factory registration is missing");
        if (makePass("split-static-array", std::array<std::string_view, 1>{"-unexpected"}, error))
            return fail("pass factory accepted an unknown option");
    }
    return 0;
}
