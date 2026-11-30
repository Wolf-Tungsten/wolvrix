#include "transform/remove_singleton_state_axis.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"

#include "dialect/grh/builders.hpp"

#include <slang/numeric/SVInt.h>

#include <algorithm>
#include <array>
#include <unordered_map>

namespace wolvrix::lib::transform {
namespace {

using namespace wolvrix::lib::core;

struct State {
    LogicalType scalarType;
    std::vector<OperationId> ports;
    bool supported = true;
};

bool isZero(const Graph& graph, ValueId index)
{
    const auto definition = graph.valueDef(index);
    if (!definition || graph.opKind(definition) != ::wolvrix::lib::dialect::grh::op::constant) return false;
    const auto attr = graph.opAttrRange(definition).find("constValue");
    if (!attr) return false;
    const auto literal = attr->value().get<std::string>();
    if (!literal) return false;
    const auto bits = slang::SVInt::fromString(*literal);
    return !bits.hasUnknown() && bits == 0;
}

ValueId createValueOp(Graph& graph, OperationKind kind, const LogicalType& type,
                      std::span<const ValueId> operands, OperationId source)
{
    const auto operation = graph.createTemporaryOperation(kind);
    const auto value = graph.createTemporaryValue(type);
    for (const auto operand : operands) graph.addOperand(operation, operand);
    graph.addResult(operation, value);
    graph.copyOpSrcLoc(operation, graph, source);
    graph.setOpSemanticIds(operation, graph.opSemanticIds(source));
    return value;
}

ValueId constant(Graph& graph, const LogicalType& type, char digit, OperationId source)
{
    const auto value = createValueOp(graph, ::wolvrix::lib::dialect::grh::op::constant, type, {}, source);
    graph.setAttr(graph.valueDef(value), "constValue",
                  std::to_string(type.width) + (type.isSigned ? "'sb" : "'b") + digit);
    return value;
}

ValueId isValidIndex(Graph& graph, ValueId index, OperationId source)
{
    const auto zero = constant(graph, graph.valueLogicalType(index), '0', source);
    const LogicalType bit{ValueType::Logic, 1, false, graph.valueDomain(index)};
    return createValueOp(graph, ::wolvrix::lib::dialect::grh::op::caseEq, bit, std::array{index, zero}, source);
}

// This slot denotes the original FIRRTL element, even though the physical
// state no longer has an array axis.
void projectSingleton(SemanticBinding& binding)
{
    if (binding.shape.size() == 1 && binding.shape.front() == 1)
        binding.projection = {0};
}

void rewriteRead(Graph& graph, OperationId port, const LogicalType& type, const std::string& symbol)
{
    const auto oldValue = graph.opResults(port).front();
    const auto args = graph.opOperands(port);
    const auto index = args.empty() ? ValueId{} : args.front();
    if (index && isZero(graph, index)) {
        graph.eraseOperand(port, 0);
        graph.setOpKind(port, ::wolvrix::lib::dialect::grh::op::registerReadPort);
        auto bindings = graph.semanticBindingsForValue(oldValue);
        for (auto& binding : bindings)
            if (binding.operation == port && binding.role == SemanticBindingRole::RegisterCurrent)
                projectSingleton(binding);
        if (!bindings.empty()) graph.replaceSemanticBindingsForValue(oldValue, bindings);
        return;
    }

    const auto scalar = createValueOp(graph, ::wolvrix::lib::dialect::grh::op::registerReadPort, type, {}, port);
    const auto read = graph.valueDef(scalar);
    graph.setAttr(read, "regSymbol", symbol);
    graph.copyValueSrcLoc(scalar, graph, oldValue);
    for (auto binding : graph.semanticBindingsForValue(oldValue)) {
        if (binding.operation != port || binding.role != SemanticBindingRole::RegisterCurrent) continue;
        binding.operation = read;
        binding.value = scalar;
        projectSingleton(binding);
        graph.addValueSemanticIds(scalar, std::array{binding.semantic});
        graph.addSemanticBinding(std::move(binding));
    }

    graph.eraseAttr(port, "regSymbol");
    if (!index) {
        graph.setOpKind(port, ::wolvrix::lib::dialect::grh::op::arrayCreate);
        graph.addOperand(port, scalar);
        return;
    }

    // Preserve the raw array lookup's X for an unknown or invalid index.
    // FIRRTL lowering's surrounding mux still selects the configured invalid
    // value when the index is known to be out of bounds.
    const auto valid = isValidIndex(graph, index, port);
    for (auto use : graph.semanticBoundaryUsesForOperation(port)) {
        if (use.operandIndex != 0) continue;
        use.user = graph.valueDef(valid);
        graph.addSemanticBoundaryUse(std::move(use));
    }
    const auto invalid = constant(graph, type, 'x', port);
    graph.eraseOperand(port, 0);
    graph.setOpKind(port, ::wolvrix::lib::dialect::grh::op::mux);
    graph.addOperand(port, valid);
    graph.addOperand(port, scalar);
    graph.addOperand(port, invalid);
}

void rewriteWrite(Graph& graph, OperationId port, const LogicalType& type,
                  std::vector<SemanticBinding> bindings)
{
    const auto kind = graph.opKind(port);
    const bool indexed = kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort ||
                         kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
    const bool masked = kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort ||
                        kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
    const auto input = graph.opOperands(port)[indexed ? 2 : 1];
    auto data = input;
    if (!indexed) {
        data = createValueOp(graph, ::wolvrix::lib::dialect::grh::op::assign, type, std::array{input}, port);
        graph.replaceOperand(port, 1, data);
        if (masked) {
            const auto mask = graph.opOperands(port)[2];
            auto maskType = graph.valueLogicalType(mask);
            maskType.shape.clear();
            const auto scalar = createValueOp(graph, ::wolvrix::lib::dialect::grh::op::assign, maskType, std::array{mask}, port);
            graph.replaceOperand(port, 2, scalar);
        }
    } else {
        const auto index = graph.opOperands(port)[1];
        if (!isZero(graph, index)) {
            const auto enable = graph.opOperands(port).front();
            const auto valid = isValidIndex(graph, index, port);
            for (auto use : graph.semanticBoundaryUsesForOperation(port)) {
                if (use.operandIndex != 1) continue;
                use.user = graph.valueDef(valid);
                use.operandIndex = 0;
                graph.addSemanticBoundaryUse(std::move(use));
            }
            const auto guarded = createValueOp(graph, ::wolvrix::lib::dialect::grh::op::bitAnd, graph.valueLogicalType(enable),
                                               std::array{enable, valid}, port);
            graph.replaceOperand(port, 0, guarded);
        }
        graph.eraseOperand(port, 1);
        if (const auto clock = graph.opAttrRange(port).find("firrtl.clockOperand"))
            graph.setAttr(port, "firrtl.clockOperand", clock->value().asInt() - 1);
        if (const auto reset = graph.opAttrRange(port).find("firrtl.asyncResetOperand"))
            graph.setAttr(port, "firrtl.asyncResetOperand", reset->value().asInt() - 1);
        graph.setOpKind(port, masked ? ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort
                                     : ::wolvrix::lib::dialect::grh::op::registerWritePort);
    }

    for (auto& binding : bindings) {
        if (binding.role == SemanticBindingRole::RegisterNext) {
            binding.value = data;
            projectSingleton(binding);
        }
    }
    if (!bindings.empty()) graph.replaceSemanticBindingsForOperation(port, bindings, true);
}

std::size_t removeSingletonAxes(Graph& graph)
{
    std::unordered_map<OperationId, State, OperationIdHash> states;
    std::vector<OperationId> declarations;
    for (const auto operation : graph.operations()) {
        if (graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::registerDecl) continue;
        const auto attrs = graph.opAttrRange(operation);
        const auto shape = attrs.find("shape");
        if (!shape) continue;
        const auto dims = shape->value().asIntList();
        if (dims.size() != 1 || dims.front() != 1 ||
            attrs.find("firrtl.memory") || attrs.find("firrtl.memoryPipeline")) continue;
        const auto source = graph.opSrcLoc(operation);
        if (!source || source->pass != "ingest-firrtl") continue;
        auto type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, operation);
        if (type.kind != ValueType::Logic) continue;
        const auto init = ::wolvrix::lib::dialect::grh::stateInitSpec(graph, operation);
        if (std::ranges::any_of(init, [](const ::wolvrix::lib::dialect::grh::InitStep& step) { return step.kind != ::wolvrix::lib::dialect::grh::InitKind::Constant; }))
            continue;
        type.shape.clear();
        states.emplace(operation, State{std::move(type), {}});
        declarations.push_back(operation);
    }
    if (states.empty()) return 0;

    for (const auto operation : graph.operations()) {
        const auto ref = graph.opAttrRange(operation).find("regSymbol");
        if (!ref) continue;
        const auto symbol = ref->value().get<std::string>();
        if (!symbol) continue;
        const auto found = states.find(graph.findOperation(*symbol));
        if (found == states.end()) continue;
        auto& state = found->second;
        const auto kind = graph.opKind(operation);
        if (::wolvrix::lib::dialect::grh::isRegisterReadPortKind(kind) ||
            (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) && kind != ::wolvrix::lib::dialect::grh::op::registerFillPort))
            state.ports.push_back(operation);
        else
            state.supported = false;
    }

    std::unordered_map<OperationId, std::vector<SemanticBinding>, OperationIdHash> writerBindings;
    for (const auto& binding : graph.semanticBindings()) {
        if (!binding.operation || !::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph.opKind(binding.operation))) continue;
        const auto ref = graph.opAttrRange(binding.operation).find("regSymbol");
        if (!ref) continue;
        const auto symbol = ref->value().get<std::string>();
        if (symbol && states.contains(graph.findOperation(*symbol)))
            writerBindings[binding.operation].push_back(binding);
    }

    std::size_t count = 0;
    for (const auto declaration : declarations) {
        const auto& state = states.at(declaration);
        if (!state.supported) continue;
        const auto symbol = std::string(graph.symbolText(graph.operationSymbol(declaration)));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, state.scalarType);
        for (const auto port : state.ports) {
            if (::wolvrix::lib::dialect::grh::isRegisterReadPortKind(graph.opKind(port)))
                rewriteRead(graph, port, state.scalarType, symbol);
            else if (const auto found = writerBindings.find(port); found != writerBindings.end())
                rewriteWrite(graph, port, state.scalarType, std::move(found->second));
            else
                rewriteWrite(graph, port, state.scalarType, {});
        }
        ++count;
    }
    return count;
}

} // namespace

RemoveSingletonStateAxisPass::RemoveSingletonStateAxisPass()
    : core::Pass("remove-singleton-state-axis", "remove-singleton-state-axis",
           "Remove the sole axis of single-element internal FIRRTL register arrays", detail::validateRtlInput)
{
}

core::PassResult RemoveSingletonStateAxisPass::run()
{
    std::size_t count = 0;
    for (auto* graph : graphs()) count += removeSingletonAxes(*graph);
    logInfo("scalarized registers=" + std::to_string(count));
    return core::PassResult{.changed = count != 0};
}

} // namespace wolvrix::lib::transform
