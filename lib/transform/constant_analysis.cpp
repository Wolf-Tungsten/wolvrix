#include "transform/constant_analysis.hpp"
#include "dialect/grh/ops.hpp"

#include "constant_state.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "core/op_definition.hpp"
#include "transform/semantic_exchange.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/system_function.hpp"
#include "logic_eval.hpp"
#include "rewrite.hpp"
#include "transform/node_evolution.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <unordered_map>
#include <vector>

namespace wolvrix::lib::transform {
namespace {

using namespace core;

constexpr auto kFoldedMemoryRead = "firrtl.foldedMemoryRead";

void verifyWhole(Graph& graph)
{
    if (const auto problem = graph.validateUseLists(); !problem.empty())
        throw std::invalid_argument(problem);
    detail::verifyBaseOperations(graph, "constant-analysis");
    if (const auto problems = graph.validateSemanticTree(); !problems.empty())
        throw std::invalid_argument(problems.front());
    if (const auto problems = graph.validateSemanticBindings(); !problems.empty())
        throw std::invalid_argument(problems.front());
}

bool isFoldable(OperationKind kind)
{
    switch (kind) {
    case ::wolvrix::lib::dialect::grh::op::constant:
    case ::wolvrix::lib::dialect::grh::op::add: case ::wolvrix::lib::dialect::grh::op::sub: case ::wolvrix::lib::dialect::grh::op::mul:
    case ::wolvrix::lib::dialect::grh::op::div: case ::wolvrix::lib::dialect::grh::op::mod:
    case ::wolvrix::lib::dialect::grh::op::eq: case ::wolvrix::lib::dialect::grh::op::ne: case ::wolvrix::lib::dialect::grh::op::caseEq:
    case ::wolvrix::lib::dialect::grh::op::caseNe: case ::wolvrix::lib::dialect::grh::op::wildcardEq: case ::wolvrix::lib::dialect::grh::op::wildcardNe:
    case ::wolvrix::lib::dialect::grh::op::lt: case ::wolvrix::lib::dialect::grh::op::le: case ::wolvrix::lib::dialect::grh::op::gt: case ::wolvrix::lib::dialect::grh::op::ge:
    case ::wolvrix::lib::dialect::grh::op::bitAnd: case ::wolvrix::lib::dialect::grh::op::bitOr: case ::wolvrix::lib::dialect::grh::op::bitXor:
    case ::wolvrix::lib::dialect::grh::op::bitXnor: case ::wolvrix::lib::dialect::grh::op::bitNot:
    case ::wolvrix::lib::dialect::grh::op::logicAnd: case ::wolvrix::lib::dialect::grh::op::logicOr: case ::wolvrix::lib::dialect::grh::op::logicNot:
    case ::wolvrix::lib::dialect::grh::op::reduceAnd: case ::wolvrix::lib::dialect::grh::op::reduceOr: case ::wolvrix::lib::dialect::grh::op::reduceXor:
    case ::wolvrix::lib::dialect::grh::op::reduceNor: case ::wolvrix::lib::dialect::grh::op::reduceNand: case ::wolvrix::lib::dialect::grh::op::reduceXnor:
    case ::wolvrix::lib::dialect::grh::op::shl: case ::wolvrix::lib::dialect::grh::op::lShr: case ::wolvrix::lib::dialect::grh::op::aShr:
    case ::wolvrix::lib::dialect::grh::op::mux: case ::wolvrix::lib::dialect::grh::op::assign: case ::wolvrix::lib::dialect::grh::op::concat:
    case ::wolvrix::lib::dialect::grh::op::arrayCreate: case ::wolvrix::lib::dialect::grh::op::combArrayUpdate: case ::wolvrix::lib::dialect::grh::op::replicate:
    case ::wolvrix::lib::dialect::grh::op::sliceStatic: case ::wolvrix::lib::dialect::grh::op::sliceDynamic: case ::wolvrix::lib::dialect::grh::op::sliceArray:
        return true;
    default:
        return false;
    }
}

bool isPureSystemFunction(const Graph& graph, OperationId op)
{
    return graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::systemFunction &&
        ::wolvrix::lib::dialect::grh::systemFunctionEffect(graph, op) == "pure";
}

bool isNamedAssignment(const Graph& graph, OperationId op, ValueId result, bool twoState)
{
    if (!graph.semanticTree() || graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::assign ||
        graph.valueIsOutput(result) || graph.valueIsInout(result)) return false;
    const auto operands = graph.opOperands(op);
    if (operands.size() != 1 || !graph.sameValueType(operands.front(), result)) return false;
    const auto input = operands.front();
    const auto sources = graph.valueSemanticIds(input);
    const auto targets = graph.valueSemanticIds(result);
    if (sources.empty() || targets.empty()) return false;
    if (twoState) {
        const auto bits = detail::constantBits(graph, input);
        if (bits && bits->hasUnknown()) return false;
    }
    const auto references = graph.semanticBoundaryUsesForOperation(op);
    return std::ranges::any_of(references, [&](const auto& use) {
        return use.kind == "data" && use.value == input && use.operandIndex == 0 &&
            use.source != use.target && std::ranges::find(sources, use.source) != sources.end() &&
            std::ranges::find(targets, use.target) != targets.end();
    });
}

bool forwardsNarrowedSlice(const Graph& graph, OperationId op, ValueId value)
{
    if (!graph.semanticTree()) return false;
    while (op && graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::assign) {
        const auto operands = graph.opOperands(op);
        if (operands.size() != 1) return false;
        const auto input = operands.front();
        if (readAttribute<bool>(graph, op, kNarrowedSliceReference).value_or(false))
            return !graph.valueSemanticIds(input).empty();
        if (!graph.sameValueType(input, value) || !graph.valueSemanticIds(input).empty() ||
            graph.valueIsInput(input) || graph.valueIsOutput(input) || graph.valueIsInout(input) ||
            !graph.semanticBindingsForValue(input).empty()) return false;
        value = input;
        op = graph.valueDef(value);
    }
    return false;
}

bool makeConstant(Graph& graph, OperationId op, slang::SVInt bits, bool twoState,
                  std::string_view reason)
{
    const auto results = graph.opResults(op);
    if (results.size() != 1 || graph.valueType(results[0]) != ValueType::Logic) return false;
    const auto result = results[0];
    // This is still the same logical result. Its former inputs retain their
    // own owners and bindings until explicit DCE; they do not become owners
    // of the folded result. Removing operands also removes their source slots.
    bits.setSigned(graph.valueSigned(result));
    bits = bits.resize(graph.valueWidth(result));
    if (twoState || graph.valueDomain(result) == LogicDomain::TwoState) bits.flattenUnknowns();
    detail::recordOperationRewrite(graph, op, reason, result);
    detail::recordOperandReplacement(graph, op, {}, reason);
    detail::rewrite(graph, op, ::wolvrix::lib::dialect::grh::op::constant, {});
    graph.setAttr(op, "constValue", bits.toString(bits.hasUnknown() ? slang::LiteralBase::Binary :
        slang::LiteralBase::Hex, true, bits.getBitWidth()));
    return true;
}

bool setConstantAssignment(Graph& graph, OperationId op, ValueId result, bool constant)
{
    constexpr auto attribute = "firrtl.constantAssignment";
    if (static_cast<bool>(graph.opAttrRange(op).find(attribute)) == constant) return false;
    detail::recordOperationRewrite(graph, op,
        constant ? "mark_constant_assignment" : "clear_constant_assignment", result);
    if (constant) graph.setAttr(op, attribute, true);
    else graph.eraseAttr(op, attribute);
    return true;
}

std::vector<OperationId> topologicalOrder(const Graph& graph)
{
    const auto operations = graph.operations();
    uint32_t lastIndex = 0;
    for (const auto op : operations) lastIndex = std::max(lastIndex, op.index);
    std::vector<std::size_t> pendingInputs(static_cast<std::size_t>(lastIndex) + 1);
    std::vector<OperationId> order;
    order.reserve(operations.size());
    for (const auto op : operations) {
        auto& count = pendingInputs[op.index];
        // Count operand uses, not unique producers: valueUsers enumerates
        // exactly those uses, including repeated operands and distinct
        // results from the same producer, during the matching decrement.
        for (const auto arg : graph.opOperands(op))
            if (graph.valueDef(arg)) ++count;
        if (count == 0) order.push_back(op);
    }
    // The result also serves as the FIFO. A node reaches zero exactly once,
    // so no per-operation seen set or per-edge allocation is necessary.
    for (std::size_t cursor = 0; cursor < order.size(); ++cursor) {
        const auto op = order[cursor];
        for (const auto result : graph.opResults(op))
            for (const auto user : graph.valueUsers(result)) {
                auto& count = pendingInputs[user.operation.index];
                if (--count == 0) order.push_back(user.operation);
            }
    }
    if (order.size() != operations.size())
        throw std::invalid_argument("constant-analysis requires an acyclic expanded graph");
    return order;
}

// Facts describe exact bit intervals, including genuine X/Z bits in four-state
// mode. A missing interval means dynamic, never an invented X constant.
struct Region {
    int32_t offset;
    slang::SVInt bits;
    int32_t end() const { return offset + static_cast<int32_t>(bits.getBitWidth()); }
};
struct Fact {
    std::optional<slang::SVInt> whole;
    std::vector<Region> regions;
    bool fromMemoryRead = false;
    bool forwardsNarrowedSlice = false;
};
using Facts = std::vector<std::unique_ptr<Fact>>;

const Fact* fact(const Facts& facts, ValueId value)
{
    return value.index < facts.size() ? facts[value.index].get() : nullptr;
}

std::optional<slang::SVInt> project(const Fact* source, int32_t begin, int32_t width)
{
    if (!source || width <= 0 || begin < 0) return {};
    if (source->whole) {
        if (static_cast<uint64_t>(begin) + width > source->whole->getBitWidth()) return {};
        return source->whole->slice(begin + width - 1, begin);
    }
    std::vector<slang::SVInt> pieces;
    int32_t cursor = begin;
    for (const auto& region : source->regions) {
        if (region.end() <= cursor) continue;
        if (region.offset > cursor) return {};
        const auto end = std::min(begin + width, region.end());
        pieces.push_back(region.bits.slice(end - region.offset - 1, cursor - region.offset));
        cursor = end;
        if (cursor == begin + width) {
            std::reverse(pieces.begin(), pieces.end());
            return slang::SVInt::concat(pieces);
        }
    }
    return {};
}

void appendProjection(std::vector<Region>& result, const Fact* source, int32_t sourceBegin,
                      int32_t width, int32_t destination)
{
    if (!source || width <= 0) return;
    if (source->whole) {
        result.push_back({destination, source->whole->slice(sourceBegin + width - 1, sourceBegin)});
        return;
    }
    for (const auto& region : source->regions) {
        const auto begin = std::max(sourceBegin, region.offset);
        const auto end = std::min(sourceBegin + width, region.end());
        if (begin < end)
            result.push_back({destination + begin - sourceBegin,
                region.bits.slice(end - region.offset - 1, begin - region.offset)});
    }
}

Fact projected(const Fact* source, int32_t begin, int32_t width)
{
    Fact result;
    appendProjection(result.regions, source, begin, width, 0);
    result.fromMemoryRead = source && source->fromMemoryRead;
    return result;
}

Fact partialBinaryFact(const slang::SVInt& bits)
{
    Fact result;
    const auto width = static_cast<int32_t>(bits.getBitWidth());
    for (int32_t begin = 0; begin < width;) {
        while (begin < width && bits[begin].isUnknown()) ++begin;
        if (begin == width) break;
        int32_t end = begin + 1;
        while (end < width && !bits[end].isUnknown()) ++end;
        result.regions.push_back({begin, bits.slice(end - 1, begin)});
        begin = end;
    }
    return result;
}

slang::SVInt binaryPattern(const Fact& source, int32_t width)
{
    if (source.whole) return *source.whole;
    // Build the pattern from high to low. The X gaps represent varying
    // bits, and are never emitted as HDL constants.
    std::vector<slang::SVInt> pieces;
    for (auto it = source.regions.rbegin(); it != source.regions.rend(); ++it) {
        if (width > it->end())
            pieces.push_back(slang::SVInt::createFillX(width - it->end(), false));
        pieces.push_back(it->bits);
        width = it->offset;
    }
    if (width) pieces.push_back(slang::SVInt::createFillX(width, false));
    return slang::SVInt::concat(pieces);
}

void overwrite(Fact& target, int32_t begin, int32_t width, const Fact* source)
{
    std::vector<Region> kept;
    for (const auto& region : target.regions) {
        if (region.offset < begin) {
            const auto end = std::min(begin, region.end());
            if (region.offset < end)
                kept.push_back({region.offset, region.bits.slice(end - region.offset - 1, 0)});
        }
        if (region.end() > begin + width) {
            const auto start = std::max(region.offset, begin + width);
            kept.push_back({start, region.bits.slice(region.end() - region.offset - 1, start - region.offset)});
        }
    }
    appendProjection(kept, source, 0, width, begin);
    std::sort(kept.begin(), kept.end(), [](const auto& left, const auto& right) {
        return left.offset < right.offset;
    });
    target.regions = std::move(kept);
}

const slang::SVInt* whole(const Facts& facts, ValueId value)
{
    const auto* known = fact(facts, value);
    return known && known->whole ? &*known->whole : nullptr;
}

void finishFact(Fact& known, int32_t width)
{
    if (!known.whole) known.whole = project(&known, 0, width);
    if (known.whole) known.regions.clear();
}

bool samePartialFact(const Fact& lhs, const Fact& rhs)
{
    return lhs.fromMemoryRead == rhs.fromMemoryRead &&
        std::ranges::equal(lhs.regions, rhs.regions, [](const Region& left, const Region& right) {
            return left.offset == right.offset && exactlyEqual(left.bits, right.bits);
        });
}

std::optional<int32_t> arrayOffset(const Graph& graph, ValueId base,
                                  std::span<const ValueId> indices, const Facts& facts)
{
    const auto shape = graph.valueShape(base);
    if (indices.size() > shape.size()) return {};
    int64_t width = graph.valueWidth(base), offset = 0;
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto* bits = whole(facts, indices[axis]);
        if (!bits || bits->hasUnknown()) return {};
        const auto index = bits->as<uint64_t>();
        if (!index || *index >= static_cast<uint64_t>(shape[axis])) return {};
        width /= shape[axis];
        offset += static_cast<int64_t>(*index) * width;
    }
    return static_cast<int32_t>(offset);
}

std::optional<slang::SVInt> uniformArrayRead(const Graph& graph, std::span<const ValueId> args,
                                            const Facts& facts, int32_t width, bool twoState)
{
    const auto* base = whole(facts, args[0]);
    const auto shape = graph.valueShape(args[0]);
    if (!base || args.size() != 2 || shape.empty() || whole(facts, args[1]) ||
        (!twoState && graph.valueDomain(args[1]) != LogicDomain::TwoState) ||
        graph.valueSigned(args[1])) return {};
    const auto indexWidth = graph.valueWidth(args[1]);
    if (indexWidth >= std::numeric_limits<uint64_t>::digits) return {};
    const uint64_t reachable = uint64_t{1} << indexWidth;
    if (reachable > static_cast<uint64_t>(shape.front())) return {};
    const auto first = base->slice(width - 1, 0);
    for (uint64_t index = 1; index < reachable; ++index) {
        const auto offset = static_cast<int32_t>(index * width);
        if (!exactlyEqual(first, base->slice(offset + width - 1, offset))) return {};
    }
    return first;
}

Fact arrayUpdate(const Graph& graph, OperationId op, const Facts& facts)
{
    const ::wolvrix::lib::dialect::grh::CombArrayUpdateView updates(graph, op);
    const auto width = graph.valueWidth(updates.base());
    Fact result = projected(fact(facts, updates.base()), 0, width);
    const auto shape = graph.valueShape(updates.base());
    for (const auto update : updates) {
        const auto* enable = whole(facts, update.enable);
        if (enable && exactlyEqual(enable->reductionOr(), slang::logic_t(0))) continue;
        int32_t prefixOffset = 0, suffixWidth = width;
        bool allIndices = true, invalid = false;
        for (std::size_t axis = 0; axis < update.indices.size(); ++axis) {
            const auto* index = whole(facts, update.indices[axis]);
            const auto number = index && !index->hasUnknown() ? index->as<uint64_t>() : std::nullopt;
            if (number && *number >= static_cast<uint64_t>(shape[axis])) { invalid = true; break; }
            if (!number) { allIndices = false; break; }
            suffixWidth /= shape[axis];
            prefixOffset += static_cast<int32_t>(*number * suffixWidth);
        }
        if (invalid) continue;
        const bool active = enable && exactlyEqual(enable->reductionOr(), slang::logic_t(1));
        if (allIndices && active) {
            overwrite(result, prefixOffset, suffixWidth, fact(facts, update.data));
        } else if (allIndices) {
            // A possible write preserves an existing fact only when the
            // payload is exactly the same for the whole addressed suffix.
            const auto prior = project(&result, prefixOffset, suffixWidth);
            const auto payload = project(fact(facts, update.data), 0, suffixWidth);
            if (!prior || !payload || !exactlyEqual(*prior, *payload))
                overwrite(result, prefixOffset, suffixWidth, nullptr);
        } else {
            // The known index prefix bounds every possible write. Later
            // writes can establish new facts even after this invalidation.
            overwrite(result, prefixOffset, suffixWidth, nullptr);
        }
    }
    return result;
}

bool selectOperand(Graph& graph, OperationId op, std::size_t slot, std::string_view reason)
{
    const auto args = graph.opOperands(op);
    const auto count = args.size();
    const auto chosen = args[slot];
    if (graph.valueWidth(chosen) != graph.valueWidth(graph.opResults(op)[0]) ||
        graph.valueType(chosen) != ValueType::Logic ||
        graph.valueDomain(chosen) != graph.valueDomain(graph.opResults(op)[0])) return false;
    detail::recordOperationRewrite(graph, op, reason, graph.opResults(op).front());
    detail::recordOperandSelection(graph, op, slot, reason);
    for (std::size_t index = count; index-- > 0;)
        if (index != slot) graph.eraseOperand(op, index);
    detail::rewrite(graph, op, ::wolvrix::lib::dialect::grh::op::assign, std::array{chosen});
    return true;
}

ValueId assignmentSource(const Graph& graph, ValueId value)
{
    while (const auto op = graph.valueDef(value)) {
        if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::assign) break;
        const auto operands = graph.opOperands(op);
        if (operands.size() != 1 || !graph.sameValueType(operands[0], value)) break;
        value = operands[0];
    }
    return value;
}

std::optional<std::size_t> binaryIdentityOperand(const Graph& graph, OperationKind kind,
                                                 ValueId result, std::span<const ValueId> args,
                                                 const Facts& facts, bool twoState)
{
    if (kind != ::wolvrix::lib::dialect::grh::op::bitAnd && kind != ::wolvrix::lib::dialect::grh::op::bitOr && kind != ::wolvrix::lib::dialect::grh::op::mux)
        return {};
    if (!twoState)
        for (const auto arg : args)
            if (graph.valueDomain(arg) != LogicDomain::TwoState) return {};

    if (kind == ::wolvrix::lib::dialect::grh::op::mux) {
        if (args.size() != 3 || whole(facts, args[0]) || graph.valueWidth(args[0]) != 1 ||
            !graph.valueShape(result).empty() ||
            !graph.sameValueType(result, args[1]) || !graph.sameValueType(result, args[2])) return {};
        const auto* yes = whole(facts, args[1]);
        const auto* no = whole(facts, args[2]);
        // The same condition can also generate a replicated sign bit.
        if (yes && no && detail::isOnes(*yes) && detail::isZero(*no)) return 0;
        if (graph.valueWidth(result) != 1 || graph.valueSigned(result) ||
            !graph.sameValueType(result, args[0])) return {};
        if (!yes || no || !detail::isZero(*yes)) return {};

        // FIRRTL when/else lowering can produce mux(mux(c, 0, 1), 0, c).
        // Keep the outer arm's original operand and its RHS source slots.
        const auto selector = graph.valueDef(assignmentSource(graph, args[0]));
        if (!selector || graph.opKind(selector) != ::wolvrix::lib::dialect::grh::op::mux) return {};
        const auto inner = graph.opOperands(selector);
        if (inner.size() != 3 || !graph.sameValueType(result, inner[0]) ||
            !graph.sameValueType(result, inner[1]) || !graph.sameValueType(result, inner[2])) return {};
        const auto* innerYes = whole(facts, inner[1]);
        const auto* innerNo = whole(facts, inner[2]);
        if (innerYes && innerNo && detail::isZero(*innerYes) && detail::isOnes(*innerNo) &&
            assignmentSource(graph, inner[0]) == assignmentSource(graph, args[2])) return 2;
        return {};
    }

    if (args.size() != 2) return {};
    const auto* left = whole(facts, args[0]);
    const auto* right = whole(facts, args[1]);
    if ((!left && !right) || (left && right) || !graph.sameValueType(result, args[0]) ||
        !graph.sameValueType(result, args[1])) return {};
    const auto& bits = left ? *left : *right;
    if (kind == ::wolvrix::lib::dialect::grh::op::bitAnd ? detail::isOnes(bits) : detail::isZero(bits))
        return left ? 1 : 0;
    return {};
}

std::optional<slang::SVInt> partialScalar(const Graph& graph, OperationId op,
                                         const Facts& facts, bool twoState)
{
    const auto args = graph.opOperands(op);
    if (args.size() != 2) return {};
    const auto kind = graph.opKind(op);
    const auto width = graph.valueWidth(graph.opResults(op)[0]);
    const bool binary = twoState || (graph.valueDomain(args[0]) == LogicDomain::TwoState &&
                                     graph.valueDomain(args[1]) == LogicDomain::TwoState);
    for (std::size_t index = 0; index < 2; ++index) {
        const auto* bits = whole(facts, args[index]);
        if (!bits) continue;
        const bool zero = detail::isZero(*bits);
        auto extended = *bits;
        const auto commonWidth = std::max(graph.valueWidth(args[0]), graph.valueWidth(args[1]));
        if (extended.getBitWidth() < static_cast<uint32_t>(commonWidth))
            extended = extended.extend(commonWidth, graph.valueSigned(args[0]) && graph.valueSigned(args[1]));
        if (width < commonWidth) extended = extended.trunc(width);
        const bool ones = !extended.hasUnknown() && exactlyEqual(extended.reductionAnd(), slang::logic_t(1));
        if ((kind == ::wolvrix::lib::dialect::grh::op::bitAnd && zero) || (kind == ::wolvrix::lib::dialect::grh::op::mul && zero && binary))
            return slang::SVInt(width, 0, false);
        if (kind == ::wolvrix::lib::dialect::grh::op::bitOr && ones) return extended;
        if (kind == ::wolvrix::lib::dialect::grh::op::logicAnd && zero) return slang::SVInt(1, 0, false);
        if (kind == ::wolvrix::lib::dialect::grh::op::logicOr && exactlyEqual(bits->reductionOr(), slang::logic_t(1)))
            return slang::SVInt(1, 1, false);
    }
    const auto* right = whole(facts, args[1]);
    if (binary && !graph.valueSigned(args[0]) && !graph.valueSigned(args[1]) &&
        right && !right->hasUnknown()) {
        if (kind == ::wolvrix::lib::dialect::grh::op::lt || kind == ::wolvrix::lib::dialect::grh::op::ge) {
            const auto leftWidth = graph.valueWidth(args[0]);
            bool alwaysBelow = right->getBitWidth() > static_cast<uint32_t>(leftWidth) &&
                static_cast<bool>(right->slice(right->getBitWidth() - 1, leftWidth).reductionOr());
            if (!alwaysBelow) {
                // Ingest can widen an array index before testing its bound.
                // A known zero above the original index still limits its range.
                const auto* left = fact(facts, args[0]);
                if (left && !left->whole) {
                    auto inverted = ~binaryPattern(*left, leftWidth);
                    inverted.flattenUnknowns();
                    alwaysBelow = static_cast<bool>((~inverted) < *right);
                }
            }
            if (alwaysBelow || detail::isZero(*right))
                return slang::SVInt(1, alwaysBelow == (kind == ::wolvrix::lib::dialect::grh::op::lt), false);
        }
    }
    if (binary && kind == ::wolvrix::lib::dialect::grh::op::eq && !graph.valueSigned(args[0]) && !graph.valueSigned(args[1])) {
        for (std::size_t index = 0; index < 2; ++index)
            if (const auto* bits = whole(facts, args[index]); bits &&
                bits->getBitWidth() > static_cast<uint32_t>(graph.valueWidth(args[1 - index]))) {
                const auto high = bits->slice(bits->getBitWidth() - 1, graph.valueWidth(args[1 - index]));
                if (!high.hasUnknown() && exactlyEqual(high.reductionOr(), slang::logic_t(1)))
                    return slang::SVInt(1, 0, false);
            }
    }
    return {};
}

struct Counts { std::size_t folded = 0, selected = 0, state = 0, constantAssignments = 0; };

// The valid register samples the same predicate that enables the data writer.
// On a cycle with valid=1, the two registers have just sampled together.
class ValidQualifiedWrites {
public:
    explicit ValidQualifiedWrites(const Graph& graph) : graph_(graph) {
        for (const auto op : graph.operations()) {
            if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph.opKind(op))) continue;
            const auto symbol = readAttribute<std::string>(graph, op, "regSymbol");
            if (!symbol) continue;
            const auto state = graph.findOperation(*symbol);
            const auto [at, inserted] = writers_.try_emplace(state, op);
            if (!inserted) at->second = {};
        }
    }

    bool writesOneWhenValid(ValueId valid, ValueId data, const Facts& facts) const {
        const auto qualifier = writer(valid), payload = writer(data);
        if (!qualifier || !payload || !startsAtZero(valid)) return false;
        const auto q = graph_.opOperands(qualifier), p = graph_.opOperands(payload);
        const auto* enabled = whole(facts, q[0]);
        const auto* one = whole(facts, p[1]);
        return enabled && detail::isOnes(*enabled) && one && detail::isOnes(*one) &&
            graph_.valueWidth(q[1]) == 1 && graph_.valueWidth(p[0]) == 1 &&
            assignmentSource(graph_, q[1]) == assignmentSource(graph_, p[0]) &&
            assignmentSource(graph_, q[2]) == assignmentSource(graph_, p[2]);
    }

private:
    OperationId state(ValueId read) const {
        const auto op = graph_.valueDef(assignmentSource(graph_, read));
        if (!op || graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerReadPort) return {};
        const auto symbol = readAttribute<std::string>(graph_, op, "regSymbol");
        return symbol ? graph_.findOperation(*symbol) : OperationId{};
    }

    OperationId writer(ValueId read) const {
        if (graph_.valueWidth(read) != 1 || !graph_.valueShape(read).empty()) return {};
        const auto found = writers_.find(state(read));
        if (found == writers_.end() || !found->second) return {};
        const auto op = found->second;
        if (graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerWritePort || graph_.opOperands(op).size() != 3 ||
            ::wolvrix::lib::dialect::grh::firstEventOperandIndex(graph_, op) != 2 ||
            readAttribute<std::vector<std::string>>(graph_, op, "eventEdge") !=
                std::vector<std::string>{"posedge"}) return {};
        return op;
    }

    bool startsAtZero(ValueId valid) const {
        const auto init = ::wolvrix::lib::dialect::grh::stateInitSpec(graph_, state(valid));
        if (init.size() != 1 || init.front().kind != ::wolvrix::lib::dialect::grh::InitKind::Constant || init.front().random) return false;
        auto bits = slang::SVInt::fromString(init.front().value).resize(1);
        bits.flattenUnknowns();
        return detail::isZero(bits);
    }

    const Graph& graph_;
    std::unordered_map<OperationId, OperationId, OperationIdHash> writers_;
};

bool simplifyValidMux(Graph& graph, OperationId op, const Facts& facts, const ValidQualifiedWrites& writes)
{
    if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::mux) return false;
    const auto args = graph.opOperands(op), results = graph.opResults(op);
    if (args.size() != 3 || results.size() != 1) return false;
    const auto result = results.front();
    if (graph.valueWidth(result) != 1 || !graph.sameValueType(result, args[0]) ||
        !graph.sameValueType(result, args[1]) || !graph.sameValueType(result, args[2])) return false;
    const auto* fallback = whole(facts, args[2]);
    return fallback && detail::isZero(*fallback) &&
        writes.writesOneWhenValid(args[0], args[1], facts) &&
        selectOperand(graph, op, 0, "valid_qualified_mux");
}

bool propagate(Graph& graph, OperationId op, bool twoState, Facts& facts, Counts& counts)
{
    auto kind = graph.opKind(op);
    const auto results = graph.opResults(op);
    if (results.size() != 1) return false;
    const auto result = results.front();
    if (graph.valueType(result) != ValueType::Logic) return false;
    const auto width = graph.valueWidth(result);
    if (width <= 0) return false;
    auto& previous = facts[result.index];
    Fact known;
    if (kind == ::wolvrix::lib::dialect::grh::op::constant) {
        if (previous) return false;
        known.whole = detail::constantBits(graph, result);
        if (known.whole && twoState) known.whole->flattenUnknowns();
        known.fromMemoryRead = readAttribute<bool>(graph, op, kFoldedMemoryRead).value_or(false);
        if (known.whole) previous = std::make_unique<Fact>(std::move(known));
        return previous != nullptr;
    }
    const bool pureFunction = isPureSystemFunction(graph, op);
    if ((!isFoldable(kind) && !pureFunction) ||
        (operationEffect(graph, op) != OpEffect::Pure && !pureFunction)) return false;
    auto args = graph.opOperands(op);
    if (const auto slot = binaryIdentityOperand(graph, kind, result, args, facts, twoState)) {
        if (kind == ::wolvrix::lib::dialect::grh::op::mux && *slot == 0 && width > 1) {
            const auto selector = args[0];
            constexpr std::string_view reason = "mux_selector_replication";
            detail::recordOperationRewrite(graph, op, reason, result);
            detail::recordOperandSelection(graph, op, 0, reason);
            graph.eraseOperand(op, 2);
            graph.eraseOperand(op, 1);
            detail::rewrite(graph, op, ::wolvrix::lib::dialect::grh::op::replicate, std::array{selector});
            graph.setAttr(op, "rep", static_cast<int64_t>(width));
            ++counts.selected;
            kind = ::wolvrix::lib::dialect::grh::op::replicate;
        } else if (selectOperand(graph, op, *slot, "identity_operand")) {
            ++counts.selected;
            kind = ::wolvrix::lib::dialect::grh::op::assign;
        }
        args = graph.opOperands(op);
    }
    if (kind == ::wolvrix::lib::dialect::grh::op::mux && args.size() == 3) {
        const auto* selector = whole(facts, args[0]);
        std::optional<std::size_t> chosen;
        if (selector) {
            const auto truth = selector->reductionOr();
            if (!truth.isUnknown()) chosen = static_cast<bool>(truth) ? 1 : 2;
        }
        if (!chosen && args[1] == args[2]) chosen = 1;
        if (!chosen && !selector) {
            const auto* left = whole(facts, args[1]);
            const auto* right = whole(facts, args[2]);
            if (left && right && left->getBitWidth() == right->getBitWidth() && exactlyEqual(*left, *right))
                chosen = 1;
        }
        if (chosen) {
            if (const auto* selected = whole(facts, args[*chosen])) {
                known.whole = *selected;
                known.fromMemoryRead = fact(facts, args[*chosen])->fromMemoryRead ||
                    (!selector && args[1] != args[2] && fact(facts, args[2])->fromMemoryRead);
                // Match conditional evaluation before result conversion:
                // first equalize arm widths with their common signedness,
                // then apply the result's own sign/width normalization.
                const auto armWidth = std::max(graph.valueWidth(args[1]), graph.valueWidth(args[2]));
                if (known.whole->getBitWidth() < static_cast<uint32_t>(armWidth))
                    *known.whole = known.whole->extend(armWidth,
                        graph.valueSigned(args[1]) && graph.valueSigned(args[2]));
                known.whole->setSigned(graph.valueSigned(result));
                *known.whole = known.whole->resize(width);
            } else if (selectOperand(graph, op, *chosen,
                                     selector ? "constant_mux_selector" : "equal_mux_arms")) {
                ++counts.selected;
                kind = ::wolvrix::lib::dialect::grh::op::assign;
                args = graph.opOperands(op);
            }
        } else if (twoState && !selector) {
            const auto* left = fact(facts, args[1]);
            const auto* right = fact(facts, args[2]);
            if (left && right && (!left->whole || !right->whole)) {
                const auto commonWidth = std::max(graph.valueWidth(args[1]), graph.valueWidth(args[2]));
                const bool bothSigned = graph.valueSigned(args[1]) && graph.valueSigned(args[2]);
                const auto arm = [&](const Fact& source, ValueId value) {
                    auto bits = binaryPattern(source, graph.valueWidth(value));
                    return bits.getBitWidth() < static_cast<uint32_t>(commonWidth) ?
                        bits.extend(commonWidth, bothSigned) : bits;
                };
                auto common = slang::SVInt::conditional(slang::SVInt::createFillX(1, false),
                    arm(*left, args[1]), arm(*right, args[2]));
                common.setSigned(graph.valueSigned(result));
                known = partialBinaryFact(common.resize(width));
                known.fromMemoryRead = left->fromMemoryRead || right->fromMemoryRead;
            }
        }
    }
    std::vector<slang::SVInt> operands;
    bool allConstant = true;
    operands.reserve(args.size());
    for (const auto arg : args) {
        if (const auto* bits = whole(facts, arg)) operands.push_back(*bits);
        else { allConstant = false; break; }
    }
    const bool validArrayRead = kind != ::wolvrix::lib::dialect::grh::op::sliceArray ||
        (args.size() > 1 && arrayOffset(graph, args[0], args.subspan(1), facts).has_value());
    if (!known.whole && allConstant && validArrayRead && !((kind == ::wolvrix::lib::dialect::grh::op::div || kind == ::wolvrix::lib::dialect::grh::op::mod) &&
            operands.size() == 2 && detail::isZero(operands[1]))) {
        if (kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate)
            known.whole = ::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, op, operands);
        else known.whole = detail::evaluateLogicOperation(graph, op, operands, kind);
    }
    if (!known.whole && kind == ::wolvrix::lib::dialect::grh::op::sliceArray && args.size() == 2 && !validArrayRead)
        known.whole = uniformArrayRead(graph, args, facts, width, twoState);
    if (!known.whole && known.regions.empty()) known.whole = partialScalar(graph, op, facts, twoState);
    if (!known.whole && known.regions.empty()) {
        if (kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) known = arrayUpdate(graph, op, facts);
        else if (kind == ::wolvrix::lib::dialect::grh::op::assign && args.size() == 1 && graph.valueWidth(args[0]) == width)
            known = projected(fact(facts, args[0]), 0, width);
        else if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray && args.size() > 1) {
            if (const auto offset = arrayOffset(graph, args[0], args.subspan(1), facts))
                known = projected(fact(facts, args[0]), *offset, width);
        } else if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic && args.size() == 1) {
            const auto begin = readAttribute<int64_t>(graph, op, "sliceStart");
            if (begin && *begin >= 0 && *begin + width <= graph.valueWidth(args[0]))
                known = projected(fact(facts, args[0]), static_cast<int32_t>(*begin), width);
        } else if (kind == ::wolvrix::lib::dialect::grh::op::arrayCreate || kind == ::wolvrix::lib::dialect::grh::op::concat) {
            int32_t offset = 0;
            for (std::size_t index = 0; index < args.size(); ++index) {
                const auto arg = args[kind == ::wolvrix::lib::dialect::grh::op::arrayCreate ? index : args.size() - index - 1];
                appendProjection(known.regions, fact(facts, arg), 0, graph.valueWidth(arg), offset);
                offset += graph.valueWidth(arg);
            }
        }
    }
    if (twoState || graph.valueDomain(result) == LogicDomain::TwoState)
        for (auto& region : known.regions) region.bits.flattenUnknowns();
    finishFact(known, width);
    if (known.whole) {
        known.whole->setSigned(graph.valueSigned(result));
        *known.whole = known.whole->resize(width);
        if (twoState || graph.valueDomain(result) == LogicDomain::TwoState) known.whole->flattenUnknowns();
        const bool assignment = kind == ::wolvrix::lib::dialect::grh::op::assign && args.size() == 1;
        const bool identity = assignment && graph.sameValueType(args.front(), result);
        const auto* source = identity ? fact(facts, args.front()) : nullptr;
        if (identity)
            known.fromMemoryRead = source && source->fromMemoryRead;
        if (assignment && forwardsNarrowedSlice(graph, op, result)) {
            // Publish the constant fact while retaining the reference created by
            // UsedBits. Folding it here would orphan the named slice source.
            known.forwardsNarrowedSlice = true;
            if (setConstantAssignment(graph, op, result, false)) ++counts.constantAssignments;
        } else if (isNamedAssignment(graph, op, result, twoState)) {
            // Keep forwarding through a named narrowed-slice reference or a
            // folded memory read eligible for AliasAnalysis.
            known.forwardsNarrowedSlice = source && source->forwardsNarrowedSlice;
            if (setConstantAssignment(graph, op, result, !known.fromMemoryRead && !known.forwardsNarrowedSlice))
                ++counts.constantAssignments;
        } else if (makeConstant(graph, op, *known.whole, twoState, "fold_constant_result")) {
            if (known.fromMemoryRead) graph.setAttr(op, kFoldedMemoryRead, true);
            ++counts.folded;
        }
    } else if (kind == ::wolvrix::lib::dialect::grh::op::assign && setConstantAssignment(graph, op, result, false)) {
        ++counts.constantAssignments;
    }
    const bool hadFact = previous != nullptr;
    if (known.whole || !known.regions.empty()) previous = std::make_unique<Fact>(std::move(known));
    else previous.reset();
    return hadFact || previous != nullptr;
}

Counts analyze(Graph& graph, bool twoState)
{
    Counts counts;
    const auto order = topologicalOrder(graph);
    uint32_t lastValue = 0;
    for (const auto value : graph.values()) lastValue = std::max(lastValue, value.index);
    Facts facts(static_cast<std::size_t>(lastValue) + 1);
    for (const auto op : order) propagate(graph, op, twoState, facts, counts);
    // State writer data may appear later than a mux in the combinational order.
    std::optional<ValidQualifiedWrites> qualifiedWrites;
    if (twoState) qualifiedWrites.emplace(graph);

    std::vector<std::size_t> rank;
    std::vector<bool> pending;
    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> work;
    const auto enqueueUsers = [&](ValueId value) {
        for (const auto user : graph.valueUsers(value)) {
            const auto index = rank[user.operation.index];
            if (pending[index]) continue;
            pending[index] = true;
            work.push(index);
        }
    };
    bool checkQualified = twoState;
    while (true) {
        const auto states = detail::findConstantStateReads(graph, twoState, true);
        std::size_t changed = 0;
        for (const auto& state : states) {
            if (graph.opKind(state.operation) == ::wolvrix::lib::dialect::grh::op::constant) continue;
            const auto result = graph.opResults(state.operation).front();
            if (state.bits.hasUnknown()) {
                auto known = partialBinaryFact(state.bits);
                known.fromMemoryRead = state.fromFirrtlMemory;
                const auto* previous = fact(facts, result);
                if (previous && samePartialFact(*previous, known)) continue;
                facts[result.index] = std::make_unique<Fact>(std::move(known));
            } else {
                if (!makeConstant(graph, state.operation, state.bits, twoState, "fold_constant_state_read")) continue;
                if (state.fromFirrtlMemory) graph.setAttr(state.operation, kFoldedMemoryRead, true);
                facts[result.index].reset();
                propagate(graph, state.operation, twoState, facts, counts);
                ++counts.state;
            }
            if (rank.empty()) {
                uint32_t lastOperation = 0;
                for (const auto op : order) lastOperation = std::max(lastOperation, op.index);
                rank.resize(static_cast<std::size_t>(lastOperation) + 1);
                for (std::size_t i = 0; i < order.size(); ++i) rank[order[i].index] = i;
                pending.resize(order.size());
            }
            enqueueUsers(result);
            ++changed;
        }
        if (!changed && checkQualified) {
            checkQualified = false;
            for (const auto op : order) {
                if (!simplifyValidMux(graph, op, facts, *qualifiedWrites)) continue;
                ++counts.selected;
                propagate(graph, op, twoState, facts, counts);
                ++changed;
            }
        }
        if (!changed) break;
        // Rewrites only remove operands, so the original topological order
        // still puts every affected producer before all of its consumers.
        while (!work.empty()) {
            const auto index = work.top();
            work.pop();
            pending[index] = false;
            const auto op = order[index];
            if (propagate(graph, op, twoState, facts, counts))
                enqueueUsers(graph.opResults(op).front());
        }
    }
    return counts;
}

} // namespace

ConstantAnalysisPass::ConstantAnalysisPass(ConstantAnalysisOptions options)
    : core::Pass("constant-analysis", "constant-analysis", "GSIM-compatible constant propagation on ordinary GRH", nullptr, false),
      options_(std::move(options))
{}


core::PassResult ConstantAnalysisPass::run()
{
    core::PassResult result;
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
        verifyWhole(graph);
        SemanticNodeEvolution evolution(graph, {}, id(), {}, true);
        evolution.begin("constant-propagation");
        const auto counts = analyze(graph, options_.twoState);
        result.changed = counts.folded != 0 || counts.selected != 0 || counts.state != 0 ||
            counts.constantAssignments != 0;
        verifyWhole(graph);
        evolution.finish();
        const auto summary = "folded=" + std::to_string(counts.folded) +
            " selected=" + std::to_string(counts.selected) + " state=" + std::to_string(counts.state) +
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
