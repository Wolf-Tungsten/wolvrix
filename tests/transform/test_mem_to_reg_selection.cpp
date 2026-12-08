#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"

#include "../../lib/transform/logic_eval.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <iostream>
#include <map>
#include <stdexcept>
#include <unordered_map>

using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace op = grh::op;
namespace tx = wolvrix::lib::transform;

namespace {

void require(bool condition, std::string_view message)
{
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

bool runPass(Design& design, PassDiagnostics& diagnostics, std::string_view name,
             std::initializer_list<std::string_view> args = {})
{
    std::string error;
    auto pass = tx::makePass(name, std::span(args), error);
    require(bool(pass), error);
    PassManager manager;
    manager.addPass(std::move(pass));
    const auto result = manager.run(design, diagnostics);
    for (const auto& diagnostic : diagnostics.messages()) {
        if (diagnostic.kind == DiagnosticKind::Error) {
            throw std::runtime_error(diagnostic.message + " (" + diagnostic.context + ")");
        }
    }
    require(result.success, "pass failed");
    return result.changed;
}

void verify(Design& design)
{
    PassDiagnostics diagnostics;
    runPass(design, diagnostics, "grh.verify");
}

OperationId addMemory(Graph& graph, std::string_view name,
                      const LogicalType& type = {ValueType::Logic, 16, false, LogicDomain::FourState, {2}})
{
    const auto symbol = graph.internSymbol(name);
    const auto declaration = graph.createOperation(op::registerDecl, symbol);
    grh::setStateLogicalType(graph, declaration, type);
    graph.addDeclaredSymbol(symbol);
    return declaration;
}

ValueId input(Graph& graph, std::string_view name, const LogicalType& type)
{
    const auto value = graph.createValue(graph.internSymbol(name), type);
    graph.bindInputPort(std::string(name), value);
    return value;
}

ValueId read(Graph& graph, std::string_view name, std::string_view symbol, const LogicalType& type,
             std::initializer_list<ValueId> indices)
{
    const auto port = graph.createTemporaryOperation(indices.size() ? op::registerReadArrayPort : op::registerReadPort);
    graph.replaceOperands(port, std::span(indices));
    graph.setAttr(port, "regSymbol", std::string(symbol));
    const auto result = graph.createValue(graph.internSymbol(name), type);
    graph.addResult(port, result);
    graph.bindOutputPort(std::string(name), result);
    return result;
}

OperationId write(Graph& graph, OperationKind kind, std::string_view symbol, int64_t order,
                  std::initializer_list<ValueId> operands, std::vector<std::string> edges = {"posedge"})
{
    const auto port = graph.createTemporaryOperation(kind);
    graph.replaceOperands(port, std::span(operands));
    graph.setAttr(port, "regSymbol", std::string(symbol));
    graph.setAttr(port, "eventEdge", std::move(edges));
    graph.setAttr(port, "writerOrder", order);
    return port;
}

void checkRow(const Graph& graph, std::string_view name, const LogicalType& expected)
{
    const auto declaration = graph.findOperation(name);
    require(bool(declaration), "missing scalar row " + std::string(name));
    require(graph.opKind(declaration) == op::registerDecl &&
            grh::stateLogicalType(graph, declaration) == expected, "incorrect scalar row type");
    require(graph.isDeclaredSymbol(graph.operationSymbol(declaration)), "lost named declaration");
}

void testSelection(bool selectAll)
{
    Design design;
    auto& graph = design.createGraph("top");
    addMemory(graph, "first");
    addMemory(graph, "second");
    addMemory(graph, "third");
    input(graph, "first$row$0", {ValueType::Logic, 1});
    verify(design);

    PassDiagnostics diagnostics;
    const auto args = selectAll ? std::initializer_list<std::string_view>{}
                                : std::initializer_list<std::string_view>{
                                    "-row-limit", "2", "-memory-symbol", "first", "-memory-symbol=third"};
    require(runPass(design, diagnostics, "mem-to-reg", args), "selection did not convert any memory");
    const LogicalType row{ValueType::Logic, 8};
    checkRow(graph, "first$row$0$m2r$1", row);
    checkRow(graph, "first$row$1", row);
    checkRow(graph, "third$row$0", row);
    checkRow(graph, "third$row$1", row);
    require(!graph.findOperation("first") && !graph.findOperation("third"), "selected memory retained");
    if (selectAll) {
        checkRow(graph, "second$row$0", row);
        require(!graph.findOperation("second"), "default selection skipped an eligible memory");
    } else {
        require(bool(graph.findOperation("second")) && !graph.findOperation("second$row$0"),
                "explicit selection changed an unselected memory");
    }
    verify(design);
}

using EvalInputs = std::unordered_map<ValueId, slang::SVInt, ValueIdHash>;

slang::SVInt evaluate(const Graph& graph, ValueId value, const EvalInputs& inputs)
{
    if (const auto found = inputs.find(value); found != inputs.end()) {
        return found->second;
    }
    const auto operation = graph.valueDef(value);
    const auto kind = graph.opKind(operation);
    if (kind == op::constant) {
        return slang::SVInt::fromString(readAttribute<std::string>(graph, operation, "constValue").value());
    }
    if (kind == op::registerReadPort) {
        const auto row = readAttribute<std::string>(graph, operation, "regSymbol").value();
        if (row == "mem$row$0") return slang::SVInt::fromString("8'sh12");
        if (row == "mem$row$1") return slang::SVInt::fromString("8'sh34");
        throw std::runtime_error("unexpected read target " + row);
    }
    std::vector<slang::SVInt> operands;
    for (const auto operand : graph.opOperands(operation)) {
        operands.push_back(evaluate(graph, operand, inputs));
    }
    return tx::detail::evaluateLogicOperation(graph, operation, operands, kind).value();
}

void testPorts()
{
    Design design;
    auto& graph = design.createGraph("top");
    const LogicalType bit{ValueType::Logic, 1};
    const LogicalType row{ValueType::Logic, 8, true, LogicDomain::TwoState};
    auto shaped = row;
    shaped.width = 16;
    shaped.shape = {2};
    addMemory(graph, "mem", shaped);
    const auto index = input(graph, "index", {ValueType::Logic, 2});
    const auto signedIndex = input(graph, "signedIndex", {ValueType::Logic, 1, true});
    const auto result = read(graph, "result", "mem", row, {index});
    const auto signedResult = read(graph, "signedResult", "mem", row, {signedIndex});
    const auto enable = input(graph, "enable", bit);
    const auto fillEnable = input(graph, "fillEnable", bit);
    const auto data = input(graph, "data", row);
    const auto highData = input(graph, "highData", row);
    const auto fillData = input(graph, "fillData", row);
    const auto mask = input(graph, "mask", {ValueType::Logic, 8});
    const auto clock = input(graph, "clock", bit);
    const auto async = input(graph, "async", bit);
    // The highest-priority writer appears first in operation order.
    const auto highWriter = write(graph, op::registerWriteArrayMaskPort, "mem", 17,
                                 {enable, index, highData, mask, clock, async}, {"posedge", "negedge"});
    graph.setAttr(highWriter, "firrtl.clockOperand", int64_t{4});
    graph.setAttr(highWriter, "firrtl.asyncResetOperand", int64_t{5});
    write(graph, op::registerWriteArrayPort, "mem", 2, {enable, signedIndex, data, clock});
    write(graph, op::registerFillPort, "mem", 8, {fillEnable, fillData, clock});
    verify(design);

    PassDiagnostics diagnostics;
    require(runPass(design, diagnostics, "mem-to-reg"), "memory accesses were not lowered");
    verify(design);
    checkRow(graph, "mem$row$0", row);
    checkRow(graph, "mem$row$1", row);
    require(!graph.findOperation("mem") && graph.outputPortValue("result") == result,
            "read rewrite changed the named result or retained the old declaration");

    for (const auto& [address, expected] : std::array{
            std::pair{0, 0x12}, std::pair{1, 0x34}, std::pair{2, 0}, std::pair{3, 0}}) {
        require(evaluate(graph, result, {{index, {2, static_cast<uint64_t>(address), false}}}).as<int>() == expected,
                "read decoder selected the wrong row or fallback");
    }
    require(evaluate(graph, result, {{index, slang::SVInt::fromString("2'b0x")}}).hasUnknown(),
            "read decoder lost four-state equality for an unknown address");
    require(evaluate(graph, signedResult, {{signedIndex, slang::SVInt::fromString("1'sb1")}}).as<int>() == 0,
            "negative signed address aliased a valid row");

    std::map<std::string, std::map<int64_t, OperationId>> writers;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (grh::isRegisterReadPortKind(kind)) {
            require(kind == op::registerReadPort, "indexed read survived");
        }
        if (grh::isRegisterWritePortKind(kind)) {
            require(kind == op::registerWritePort || kind == op::registerWriteMaskPort, "indexed or fill write survived");
            const auto symbol = readAttribute<std::string>(graph, operation, "regSymbol").value();
            const auto order = readAttribute<int64_t>(graph, operation, "writerOrder").value();
            require(writers[symbol].emplace(order, operation).second, "duplicate writer order");
        }
    }
    require(writers.size() == 2, "wrong number of write targets");
    for (std::size_t rowNumber = 0; rowNumber < 2; ++rowNumber) {
        const auto& ports = writers.at("mem$row$" + std::to_string(rowNumber));
        require(ports.size() == 3, "wrong number of writers on a row");
        const auto masked = ports.at(17);
        const auto maskedOperands = graph.opOperands(masked);
        require(graph.opKind(masked) == op::registerWriteMaskPort && maskedOperands.size() == 5 &&
                maskedOperands[1] == highData && maskedOperands[2] == mask &&
                maskedOperands[3] == clock && maskedOperands[4] == async &&
                readAttribute<std::vector<std::string>>(graph, masked, "eventEdge") ==
                    std::vector<std::string>{"posedge", "negedge"} &&
                readAttribute<int64_t>(graph, masked, "firrtl.clockOperand") == 3 &&
                readAttribute<int64_t>(graph, masked, "firrtl.asyncResetOperand") == 4,
                "masked writer lost its mask, event operands, or event edges");
        for (uint64_t address = 0; address < 4; ++address) {
            require(evaluate(graph, maskedOperands.front(),
                             {{enable, {1, 1, false}}, {index, {2, address, false}}}).as<int>()
                        == static_cast<int>(address == rowNumber),
                    "masked writer enable does not match the addressed row");
        }
        require(evaluate(graph, maskedOperands.front(),
                         {{enable, {1, 0, false}}, {index, {2, rowNumber, false}}}).as<int>() == 0,
                "indexed writer ignored its original enable");
        const auto whole = graph.opOperands(ports.at(2));
        require(whole.size() == 3 && whole[1] == data && whole[2] == clock,
                "unmasked writer lost its data or event");
        require(evaluate(graph, whole.front(),
                         {{enable, {1, 1, false}}, {signedIndex, {1, 1, true}}}).as<int>() == 0,
                "negative index activated a row writer");
        const auto fill = graph.opOperands(ports.at(8));
        require(std::ranges::equal(fill, std::array{fillEnable, fillData, clock}),
                "fill writer lost its enable, data, or event");
    }
}

void testInitialization()
{
    Design design;
    auto& graph = design.createGraph("top");
    const auto memory = addMemory(graph, "mem", {ValueType::Logic, 24, false, LogicDomain::FourState, {3}});
    grh::setStateInitSpec(graph, memory, {
        {.kind = grh::InitKind::Constant, .value = "24'h563412"},
        {.kind = grh::InitKind::Fill, .value = "8'h77", .start = 1, .count = 2},
        {.kind = grh::InitKind::Random, .start = 1, .count = 1, .seed = 31},
        {.kind = grh::InitKind::Fill, .start = 2, .count = 1, .seed = 19, .random = true},
        {.kind = grh::InitKind::Fill, .value = "8'h89", .start = 2, .count = 1},
    });
    const auto partial = addMemory(graph, "partial");
    grh::setStateInitSpec(graph, partial, {{.kind = grh::InitKind::Fill, .value = "'1", .start = 1}});
    verify(design);

    PassDiagnostics diagnostics;
    require(runPass(design, diagnostics, "mem-to-reg", {"-strict-init", "-no-strict-init"}),
            "initialization projection did not run");
    verify(design);
    auto checkLiteral = [](const grh::InitStep& step, int expected) {
        require(step.kind == grh::InitKind::Constant && !step.start && !step.count &&
                slang::SVInt::fromString(step.value).as<int>() == expected, "wrong projected constant");
    };
    const auto row0 = grh::explicitStateInitSpec(graph, graph.findOperation("mem$row$0"));
    const auto row1 = grh::explicitStateInitSpec(graph, graph.findOperation("mem$row$1"));
    const auto row2 = grh::explicitStateInitSpec(graph, graph.findOperation("mem$row$2"));
    require(row0.size() == 1 && row1.size() == 3 && row2.size() == 4, "wrong initializer counts");
    checkLiteral(row0[0], 0x12);
    checkLiteral(row1[0], 0x34);
    checkLiteral(row1[1], 0x77);
    require(row1[2] == grh::InitStep{.kind = grh::InitKind::Random, .seed = 31}, "random step was not preserved");
    checkLiteral(row2[0], 0x56);
    checkLiteral(row2[1], 0x77);
    require(row2[2] == grh::InitStep{.kind = grh::InitKind::Random, .seed = 19}, "random fill was not projected");
    checkLiteral(row2[3], 0x89);
    require(grh::explicitStateInitSpec(graph, graph.findOperation("partial$row$0")).empty(),
            "uncovered row lost its implicit default");
    const auto covered = grh::explicitStateInitSpec(graph, graph.findOperation("partial$row$1"));
    require(covered == grh::InitSpec{{.kind = grh::InitKind::Constant, .value = "'1"}},
            "open-ended fill was not projected");
}

void testRejections()
{
    Design design;
    auto& graph = design.createGraph("top");
    const LogicalType bit{ValueType::Logic, 1};
    const auto index = input(graph, "index", bit);
    const LogicalType pair{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
    const auto multi = addMemory(graph, "multi", {ValueType::Logic, 32, false, LogicDomain::FourState, {2, 2}});
    const auto partial = read(graph, "partial", "multi", pair, {index});
    const auto whole = addMemory(graph, "whole", pair);
    const auto wholeRead = read(graph, "wholeRead", "whole", pair, {});
    const auto tooDeep = addMemory(graph, "tooDeep", {ValueType::Logic, 24, false, LogicDomain::FourState, {3}});
    const auto file = addMemory(graph, "file");
    const auto implicit = addMemory(graph, "implicit");
    const auto random = addMemory(graph, "random");
    const auto unknown = addMemory(graph, "unknown");
    const auto literal = addMemory(graph, "literal");
    grh::setStateInitSpec(graph, file, {{.kind = grh::InitKind::Readmem, .file = "fixture.hex", .format = "hex"}});
    grh::setStateInitSpec(graph, random, {{.kind = grh::InitKind::Random}});
    grh::setStateInitSpec(graph, unknown, {{.kind = grh::InitKind::Fill, .value = "8'hxx"}});
    grh::setStateInitSpec(graph, literal, {{.kind = grh::InitKind::Fill, .value = "8'h41", .count = 1}});
    verify(design);

    PassDiagnostics diagnostics;
    require(runPass(design, diagnostics, "mem-to-reg", {"-row-limit=2", "-strict-init"}),
            "strict mode did not convert the known literal memory");
    require(diagnostics.messages().size() == 7, "expected one diagnostic for each rejected memory");
    for (const auto& diagnostic : diagnostics.messages()) {
        require(diagnostic.kind == DiagnosticKind::Warning, "rejection should have a warning");
    }
    require(graph.findOperation("multi") == multi && graph.opKind(graph.valueDef(partial)) == op::registerReadArrayPort &&
            graph.findOperation("whole") == whole && graph.opKind(graph.valueDef(wholeRead)) == op::registerReadPort &&
            graph.findOperation("tooDeep") == tooDeep && graph.findOperation("file") == file &&
            graph.findOperation("implicit") == implicit && graph.findOperation("random") == random &&
            graph.findOperation("unknown") == unknown && !graph.findOperation("literal"),
            "a rejected candidate was mutated");
    require(grh::explicitStateInitSpec(graph, graph.findOperation("literal$row$1")).empty(),
            "strict mode changed the uninitialized portion of an explicit fill");
    PassDiagnostics nonStrict;
    require(!runPass(design, nonStrict, "mem-to-reg", {"-no-strict-init", "-memory-symbol", "file"}) &&
            nonStrict.messages().size() == 1 && !graph.findOperation("file$row$0"),
            "non-strict mode dropped the readmem initializer");
    verify(design);

    for (const auto bad : {"-row-limit", "-row-limit=0", "-row-limit=2x", "-memory-symbol", "-memory-symbol="}) {
        std::string error;
        const std::array<std::string_view, 1> args{bad};
        require(!tx::makePass("mem-to-reg", args, error) && !error.empty(), "invalid option was accepted");
    }
}

} // namespace

int main()
{
    try {
        testSelection(false);
        testSelection(true);
        testPorts();
        testInitialization();
        testRejections();
    } catch (const std::exception& error) {
        std::cerr << "[transform-mem-to-reg-selection] " << error.what() << '\n';
        return 1;
    }
}
