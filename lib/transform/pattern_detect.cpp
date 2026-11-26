#include "transform/pattern_detect.hpp"
#include "transform/node_evolution.hpp"

#include "core/op_descriptor.hpp"
#include "grhsim/rewrite.hpp"
#include "transform/grhsim/ops.hpp"
#include "transform/verify.hpp"

#include "slang/util/SmallVector.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform {
namespace {

using namespace grh;

void requireWholeGrh(Graph& graph)
{
    if (graph.metadata(grhsim::kStage))
        throw std::invalid_argument("pattern-detect requires an unpartitioned GRH graph before grh-to-grhsim");
    for (const auto op : graph.operations())
        if (grhsim::attribute<std::vector<std::string>>(graph, op, grhsim::kPartition))
            throw std::invalid_argument("pattern-detect requires an unpartitioned GRH graph");
}

void verifyWhole(Graph& graph)
{
    if (const auto problem = grhsim::verifyGraph(graph); !problem.empty())
        throw std::invalid_argument(problem);
    for (const auto op : graph.operations())
        if (const auto problem = verifyOpDescriptor(graph, op); !problem.empty())
            throw std::invalid_argument(problem);
}

bool scalarLogic(const Graph& graph, ValueId value)
{
    const auto type = graph.valueLogicalType(value);
    return type.kind == ValueType::Logic && type.shape.empty() && type.width > 0;
}

ValueId makeConstant(Graph& graph, OperationId owner, ValueId prototype, ValueId source, slang::SVInt bits)
{
    const auto type = graph.valueLogicalType(prototype);
    bits.setSigned(type.isSigned);
    bits = bits.resize(static_cast<slang::bitwidth_t>(type.width));
    if (type.domain == LogicDomain::TwoState) bits.flattenUnknowns();
    const auto op = graph.createOperation(OperationKind::kConstant);
    const auto value = graph.createValue(type);
    graph.addResult(op, value);
    graph.setAttr(op, "constValue",
                  bits.toString(slang::LiteralBase::Hex, true, bits.getBitWidth()));
    inheritOrigin(graph, op, {owner});
    const auto sourceOp = graph.valueDef(source);
    if (const auto origins = getOriginModules(graph, sourceOp))
        mergeOriginModules(graph, op, *origins);
    if (const auto location = graph.opSrcLoc(sourceOp)) graph.setOpSrcLoc(op, *location);
    if (const auto location = graph.valueSrcLoc(source)) graph.setValueSrcLoc(value, *location);
    return value;
}

ValueId makeComparison(Graph& graph, OperationId owner, ValueId result, ValueId input, ValueId literal)
{
    const auto op = graph.createOperation(OperationKind::kEq);
    const auto value = graph.createValue(graph.valueLogicalType(result));
    graph.addOperand(op, input);
    graph.addOperand(op, literal);
    graph.addResult(op, value);
    inheritOrigin(graph, op, {owner});
    ingest::node::copyMembers(graph, owner, op);
    if (const auto location = graph.opSrcLoc(owner)) graph.setOpSrcLoc(op, *location);
    if (const auto location = graph.valueSrcLoc(result)) graph.setValueSrcLoc(value, *location);
    return value;
}

// A named input remains the same endpoint when bypassing its producer's
// consumer. Move its evidence to the actual slot in the new expression.
void forwardOperandSource(Graph& graph, OperationId before, uint32_t beforeSlot,
                          OperationId after, ValueId value)
{
    if (!graph.semanticTree()) return;
    auto references = graph.semanticBoundaryUsesForOperation(before);
    std::erase_if(references, [&](const auto& ref) {
        return ref.value != value || ref.operandIndex != beforeSlot;
    });
    for (const auto originalOwner : graph.opSemanticIds(before)) {
        if (std::ranges::any_of(references, [&](const auto& ref) { return ref.target == originalOwner; }))
            continue;
        for (const auto row : graph.semanticBoundaryUseIndicesForNode(originalOwner)) {
            const auto& ref = graph.semanticBoundaryUses()[row];
            if (!ref.user && ref.value == value) references.push_back(ref);
        }
    }
    for (const auto owner : graph.opSemanticIds(after)) {
        const bool ownReferences = std::ranges::any_of(references, [&](const auto& ref) {
            return ref.target == owner;
        });
        for (const auto& ref : references) {
            if (ref.source == owner || (ownReferences && ref.target != owner)) continue;
            graph.addSemanticBoundaryUse({ref.source, owner, value, after, 0, ref.kind});
        }
    }
}

void rewriteOperands(Graph& graph, OperationId op, OperationKind kind,
                     const std::array<ValueId, 2>& operands, std::string_view reason)
{
    if (auto* observer = graph.semanticExchangeObserver();
        observer && !observer->diagnosticOperationRemovalOnly()) {
        constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
        observer->prepareOperandRewrites(op);
        const auto old = graph.opOperands(op);
        for (uint32_t i = 0; i < old.size(); ++i)
            observer->operandRewritten(op, i, old[i], noSlot, {}, reason);
        for (uint32_t i = 0; i < operands.size(); ++i)
            observer->operandRewritten(op, noSlot, {}, i, operands[i], reason);
    }
    // Drop the old slot witnesses. A Boolean result is not the named source
    // concat, shift, or constant whose old bits it consumed.
    while (!graph.opOperands(op).empty()) graph.eraseOperand(op, graph.opOperands(op).size() - 1);
    grhsim::detail::rewrite(graph, op, kind, operands);
}

bool splitConcatEquality(Graph& graph, OperationId op)
{
    if (graph.opKind(op) != OperationKind::kEq || operationEffect(graph, op) != OpEffect::Pure ||
        graph.opOperands(op).size() != 2 || graph.opResults(op).size() != 1)
        return false;
    const auto result = graph.opResults(op)[0];
    if (!scalarLogic(graph, result) || graph.valueWidth(result) != 1) return false;
    const auto lhs = graph.opOperands(op)[0], rhs = graph.opOperands(op)[1];
    const auto concat = graph.valueDef(lhs);
    if (!concat || graph.opKind(concat) != OperationKind::kConcat || !scalarLogic(graph, lhs) ||
        graph.opOperands(concat).size() != 2 || graph.opResults(concat).size() != 1)
        return false;
    const auto high = graph.opOperands(concat)[0], low = graph.opOperands(concat)[1];
    if (!scalarLogic(graph, high) || !scalarLogic(graph, low) || !scalarLogic(graph, rhs)) return false;
    const int64_t highWidth = graph.valueWidth(high), lowWidth = graph.valueWidth(low);
    if (graph.valueWidth(lhs) != highWidth + lowWidth ||
        graph.valueWidth(rhs) != highWidth + lowWidth)
        return false;
    // A two-state concat can discard X/Z from a four-state input before the
    // comparison. Require that decomposition observes the same logic values.
    if (graph.valueDomain(lhs) == LogicDomain::TwoState &&
        (graph.valueDomain(high) != LogicDomain::TwoState || graph.valueDomain(low) != LogicDomain::TwoState))
        return false;
    const auto constant = grhsim::detail::constantBits(graph, rhs);
    if (!constant || constant->hasUnknown()) return false;

    const auto highBits = constant->slice(static_cast<slang::bitwidth_t>(highWidth + lowWidth - 1),
                                          static_cast<slang::bitwidth_t>(lowWidth));
    const auto lowBits = constant->slice(static_cast<slang::bitwidth_t>(lowWidth - 1), 0);
    const auto highConstant = makeConstant(graph, op, high, rhs, highBits);
    const auto lowConstant = makeConstant(graph, op, low, rhs, lowBits);
    const auto highEq = makeComparison(graph, op, result, high, highConstant);
    const auto lowEq = makeComparison(graph, op, result, low, lowConstant);
    forwardOperandSource(graph, concat, 0, graph.valueDef(highEq), high);
    forwardOperandSource(graph, concat, 1, graph.valueDef(lowEq), low);
    rewriteOperands(graph, op, OperationKind::kAnd, {highEq, lowEq}, "pattern_concat_equality");
    return true;
}

ValueId oneHotSource(const Graph& graph, ValueId value)
{
    slang::SmallVector<ValueId, 4> visited;
    while (const auto op = graph.valueDef(value)) {
        if (graph.opKind(op) != OperationKind::kAssign || graph.opOperands(op).size() != 1 ||
            graph.opResults(op).size() != 1 || operationEffect(graph, op) != OpEffect::Pure ||
            graph.valueIsInput(value) || graph.valueIsInout(value))
            break;
        const auto input = graph.opOperands(op)[0];
        if (!graph.sameValueType(input, value)) break;
        if (std::ranges::find(visited, value) != visited.end()) return {};
        visited.push_back(value);
        value = input;
    }
    return value;
}

bool readsValue(const Graph& graph, SemanticId node, ValueId value)
{
    const auto& tree = *graph.semanticTree();
    slang::SmallVector<ValueId, 8> pending;
    for (const auto anchor : tree.anchors(node))
        pending.push_back({anchor.index, anchor.generation, graph.id()});
    for (const auto member : tree.operations(node)) {
        const OperationId op{member.index, member.generation, graph.id()};
        if (!graph.opResults(op).empty()) continue;
        const auto operands = graph.opOperands(op);
        pending.append(operands.begin(), operands.end());
    }
    std::unordered_set<ValueId, ValueIdHash> visited;
    while (!pending.empty()) {
        const auto input = pending.back();
        pending.pop_back();
        if (input == value) return true;
        if (!input || !visited.insert(input).second) continue;
        // Another name owns the upstream expression past this endpoint.
        const auto owners = graph.valueSemanticIds(input);
        if (std::ranges::any_of(owners, [node](SemanticId owner) { return owner != node; }) &&
            std::ranges::find(owners, node) == owners.end()) continue;
        if (const auto op = graph.valueDef(input)) {
            const auto operands = graph.opOperands(op);
            pending.append(operands.begin(), operands.end());
        }
    }
    return false;
}

void dropUnusedSliceBoundary(Graph& graph, OperationId op, ValueId value)
{
    if (!graph.semanticTree()) return;
    const auto isOldBoundary = [value](const SemanticBoundaryUse& use) {
        return !use.user && use.kind == "data" && use.value == value;
    };
    for (const auto node : graph.opSemanticIds(op)) {
        const auto rows = graph.semanticBoundaryUseIndicesForNode(node);
        const auto uses = graph.semanticBoundaryUses();
        if (std::ranges::none_of(rows, [&](auto row) { return isOldBoundary(uses[row]); }) ||
            readsValue(graph, node, value)) continue;
        auto remaining = graph.semanticBoundaryUsesForNode(node);
        std::erase_if(remaining, isOldBoundary);
        graph.replaceSemanticBoundaryUsesForNode(node, remaining);
    }
}

bool simplifyOneHotSlice(Graph& graph, OperationId op, bool twoState)
{
    if (graph.opKind(op) != OperationKind::kSliceStatic || graph.opOperands(op).size() != 1 ||
        graph.opResults(op).size() != 1) return false;
    const auto result = graph.opResults(op)[0];
    if (!scalarLogic(graph, result) || graph.valueWidth(result) != 1) return false;
    const auto sliceInput = graph.opOperands(op)[0];
    auto shifted = sliceInput;
    if (!scalarLogic(graph, shifted)) return false;
    const auto start = grhsim::attribute<int64_t>(graph, op, "sliceStart");
    const auto end = grhsim::attribute<int64_t>(graph, op, "sliceEnd");
    if (!start || start != end || *start < 0 || *start >= graph.valueWidth(shifted)) return false;
    shifted = oneHotSource(graph, shifted);
    if (!shifted) return false;
    auto shift = graph.valueDef(shifted);
    // FIRRTL's UIntToOH can truncate the shift before the one-bit use.
    if (shift && graph.opKind(shift) == OperationKind::kSliceStatic &&
        graph.opOperands(shift).size() == 1 &&
        grhsim::attribute<int64_t>(graph, shift, "sliceStart") == 0 &&
        grhsim::attribute<int64_t>(graph, shift, "sliceEnd") == graph.valueWidth(shifted) - 1) {
        if (!twoState && graph.valueDomain(shifted) == LogicDomain::TwoState) return false;
        shifted = oneHotSource(graph, graph.opOperands(shift)[0]);
        if (!shifted) return false;
        shift = graph.valueDef(shifted);
    }
    if (!shift || graph.opKind(shift) != OperationKind::kShl ||
        graph.opOperands(shift).size() != 2 || graph.opResults(shift).size() != 1 ||
        !scalarLogic(graph, shifted) || *start >= graph.valueWidth(shifted)) return false;
    const auto unit = graph.opOperands(shift)[0], amount = graph.opOperands(shift)[1];
    if (!scalarLogic(graph, unit) || !scalarLogic(graph, amount) ||
        graph.valueSigned(amount) || graph.valueWidth(unit) != graph.valueWidth(shifted) ||
        (!twoState && graph.valueDomain(amount) != LogicDomain::TwoState)) return false;
    const auto index = static_cast<uint64_t>(*start);
    const auto width = graph.valueWidth(amount);
    if (width < 64 && index >= (uint64_t{1} << width)) return false;
    const auto one = grhsim::detail::constantBits(graph, unit);
    if (!one || one->hasUnknown() || *one != 1) return false;
    const auto match = makeConstant(graph, op, amount, unit,
        slang::SVInt(static_cast<slang::bitwidth_t>(width), index, false));
    rewriteOperands(graph, op, OperationKind::kEq, {amount, match}, "pattern_one_hot_bit");
    dropUnusedSliceBoundary(graph, op, sliceInput);
    forwardOperandSource(graph, shift, 1, op, amount);
    return true;
}

struct PatternCounts {
    std::size_t concatEquality = 0;
    std::size_t oneHotSlice = 0;
};

PatternCounts analyze(Graph& graph, bool twoState)
{
    PatternCounts counts;
    const std::vector<OperationId> operations(graph.operations().begin(), graph.operations().end());
    for (const auto op : operations) {
        if (!op) continue;
        if (splitConcatEquality(graph, op)) ++counts.concatEquality;
        else if (simplifyOneHotSlice(graph, op, twoState)) ++counts.oneHotSlice;
    }
    return counts;
}

} // namespace

PatternDetectPass::PatternDetectPass(PatternDetectOptions options)
    : Pass("pattern-detect", "pattern-detect", "GSIM-compatible local expression pattern detection"),
      options_(std::move(options))
{}

bool PatternDetectPass::supportsDialect(std::string_view dialect) const noexcept
{
    return dialect == "grh";
}

PassResult PatternDetectPass::run()
{
    PassResult result;
    try {
        Graph& graph = [&]() -> Graph& {
            if (options_.top.empty()) {
                if (design().topGraphs().size() != 1)
                    throw std::invalid_argument("Select exactly one top graph with -top");
                return *design().findGraph(design().topGraphs()[0]);
            }
            auto* selected = design().findGraph(options_.top);
            if (!selected) throw std::invalid_argument("Top graph does not exist: " + options_.top);
            return *selected;
        }();
        requireWholeGrh(graph);
        verifyWhole(graph);
        SemanticNodeEvolution evolution(graph, {}, id(), {}, true);
        evolution.begin("rewrite-expression-patterns");
        const auto patterns = analyze(graph, options_.twoStateSemantics);
        result.changed = patterns.concatEquality || patterns.oneHotSlice;
        verifyWhole(graph);
        evolution.finish();
        const auto summary = "concat-equality-patterns=" + std::to_string(patterns.concatEquality) +
            " one-hot-slice-patterns=" + std::to_string(patterns.oneHotSlice) +
            " operations=" + std::to_string(graph.operations().size());
        info(summary);
        logInfo(summary);
    } catch (const std::exception& error) {
        this->error(error.what());
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform
