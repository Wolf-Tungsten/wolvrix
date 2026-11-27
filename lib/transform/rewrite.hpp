#ifndef WOLVRIX_TRANSFORM_REWRITE_HPP
#define WOLVRIX_TRANSFORM_REWRITE_HPP

#include "core/attributes.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "core/op_definition.hpp"
#include "core/transform.hpp"
#include "ingest/node_attributes.hpp"
#include "input_validation.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <ostream>

namespace wolvrix::lib::transform::detail {
using namespace core;

inline void verifyBaseOperations(const Graph& graph, std::string_view pass)
{
    if (const auto problem = rtlGraphProblem(graph); !problem.empty())
        throw std::invalid_argument(std::string(pass) + ": " + problem);
    for (const OperationId op : graph.operations()) {
        if (const auto problem = rtlOperationProblem(graph, op); !problem.empty())
            throw std::invalid_argument(std::string(pass) + ": " + problem);
        if (const auto problem = verifyOpDefinition(graph, op); !problem.empty())
            throw std::invalid_argument(problem);
    }
}

inline std::optional<slang::SVInt> constantBits(const Graph& graph, ValueId value) {
    const auto op = graph.valueDef(value);
    if (!op || graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::constant || graph.valueType(value) != ValueType::Logic) return {};
    const auto literal = readAttribute<std::string>(graph, op, "constValue");
    if (!literal) return {};
    try {
        auto bits = slang::SVInt::fromString(*literal);
        bits.setSigned(graph.valueSigned(value));
        bits = bits.resize(graph.valueWidth(value));
        if (graph.valueDomain(value) == LogicDomain::TwoState) bits.flattenUnknowns();
        return bits;
    } catch (const std::exception&) { return {}; }
}

inline bool isZero(const slang::SVInt& bits) { return !bits.hasUnknown() && bits == 0; }
inline bool isOnes(const slang::SVInt& bits) { return !bits.hasUnknown() && (~bits) == 0; }

inline void recordOperationRewrite(Graph& graph, OperationId op, std::string_view reason,
                                   ValueId result = {}) {
    auto* observer = graph.semanticExchangeObserver();
    if (!observer || observer->diagnosticOperationRemovalOnly()) return;
    for (const auto owner : graph.opSemanticIds(op)) {
        observer->decision(owner, "replace", reason, {}, {}, {}, {result.index, op.index, 0});
        observer->touch(owner, false);
    }
    for (const auto value : graph.opResults(op)) observer->valueDependenciesChanged(value);
}

// Record a surviving operand at its actual successor slot before the caller
// erases the other operands and shifts the surviving use.
inline void recordOperandSelection(Graph& graph, OperationId op, std::size_t kept,
                                   std::string_view reason) {
    auto* observer = graph.semanticExchangeObserver();
    if (!observer || observer->diagnosticOperationRemovalOnly()) return;
    constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
    const auto operands = graph.opOperands(op);
    for (uint32_t slot = 0; slot < operands.size(); ++slot) {
        if (slot != kept) observer->operandRewritten(op, slot, operands[slot], noSlot, {}, reason);
        else if (slot != 0) observer->operandRewritten(op, slot, operands[slot], 0, operands[slot], reason);
    }
}

// The caller's replacement preserves slot indices and changes the suffix
// length. Callers that deliberately transport a use use the selection hook.
inline void recordOperandReplacement(Graph& graph, OperationId op, std::span<const ValueId> replacement,
                                     std::string_view reason) {
    auto* observer = graph.semanticExchangeObserver();
    if (!observer || observer->diagnosticOperationRemovalOnly()) return;
    constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
    const auto original = graph.opOperands(op);
    for (uint32_t slot = 0; slot < std::max(original.size(), replacement.size()); ++slot) {
        const ValueId before = slot < original.size() ? original[slot] : ValueId{};
        const ValueId after = slot < replacement.size() ? replacement[slot] : ValueId{};
        if (before != after)
            observer->operandRewritten(op, before ? slot : noSlot, before, after ? slot : noSlot, after, reason);
    }
}

inline void replaceOperands(Graph& graph, OperationId op, std::span<const ValueId> operands) {
    // The input may alias this operation's own operand storage. Snapshot it
    // before editing, and leave unchanged uses in place (notably clock/enable
    // values whose fanout can span the complete expanded graph).
    const std::vector<ValueId> replacement(operands.begin(), operands.end());
    while (graph.opOperands(op).size() > replacement.size())
        graph.eraseOperand(op, graph.opOperands(op).size() - 1);
    const auto common = graph.opOperands(op).size();
    for (std::size_t i = 0; i < common; ++i)
        graph.replaceOperand(op, i, replacement[i]);
    for (std::size_t i = common; i < replacement.size(); ++i)
        graph.addOperand(op, replacement[i]);
}

inline void rewrite(Graph& graph, OperationId op, OperationKind kind, std::span<const ValueId> operands) {
    std::vector<std::string> erase;
    for (const auto attr : graph.opAttrRange(op))
        if (attr.key() != core::detail::kOriginModulesKey && !ingest::node::isAttribute(attr.key()))
            erase.emplace_back(attr.key());
    for (const auto& key : erase) graph.eraseAttr(op, key);
    replaceOperands(graph, op, operands);
    graph.setOpKind(op, kind);
}

inline void mergeOrigins(Graph& graph, OperationId target, std::initializer_list<OperationId> sources) {
    for (const auto source : sources)
        if (source) {
            if (const auto origins = core::detail::getOriginModules(graph, source)) core::detail::mergeOriginModules(graph, target, *origins);
            // Source-level SemanticTree identities are independent of the
            // legacy FIRRTL node attributes. Keep result positions aligned
            // when carrying identities to the surviving operation.
            if (target) {
                graph.mergeOpSemanticIds(target, source);
                const auto targetResults = graph.opResults(target);
                const auto sourceResults = graph.opResults(source);
                const auto count = std::min(targetResults.size(), sourceResults.size());
                for (std::size_t i = 0; i < count; ++i)
                    graph.mergeValueSemanticIds(targetResults[i], sourceResults[i]);
            }
            if (source != target && ingest::node::annotated(graph, source)) {
                auto hints = ingest::node::read(graph, source); hints.roots.clear();
                ingest::node::write(graph, target, ingest::node::unite(ingest::node::read(graph, target),
                    hints, ingest::node::MergeReason::SameComputation));
            }
        }
}

inline void encode(std::ostream& out, const AttributeValue& attribute) {
    out << attribute.index() << ':';
    const auto element = [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string>) out << value.size() << ':' << value;
        else out << std::setprecision(17) << value << ';';
    };
    std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string> || std::is_arithmetic_v<T>) element(value);
        else { out << value.size() << '['; for (const auto& entry : value) element(entry); out << ']'; }
    }, attribute);
}

inline void encode(std::ostream& out, AttrValueView attribute) {
    out << static_cast<unsigned>(attribute.kind()) << ':';
    const auto element = [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string_view>) out << value.size() << ':' << value;
        else out << std::setprecision(17) << value << ';';
    };
    const auto list = [&](const auto& values) {
        out << values.size() << '[';
        for (const auto value : values) element(value);
        out << ']';
    };
    switch (attribute.kind()) {
    case AttrValueKind::Bool: element(attribute.asBool()); break;
    case AttrValueKind::Int: element(attribute.asInt()); break;
    case AttrValueKind::Double: element(attribute.asDouble()); break;
    case AttrValueKind::String: element(attribute.asString()); break;
    case AttrValueKind::BoolList: list(attribute.asBoolList()); break;
    case AttrValueKind::IntList: list(attribute.asIntList()); break;
    case AttrValueKind::DoubleList: list(attribute.asDoubleList()); break;
    case AttrValueKind::StringList: list(attribute.asStringList()); break;
    }
}

inline void encode(std::ostream& out, const LogicalType& type) {
    out << static_cast<unsigned>(type.kind) << ',' << type.width << ',' << type.isSigned << ','
        << static_cast<unsigned>(type.domain) << ',';
    for (const auto dim : type.shape) out << dim << ',';
    out << ';';
}

} // namespace wolvrix::lib::transform::detail

#endif
