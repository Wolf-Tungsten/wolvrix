#include "local-rules.hpp"

#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <string_view>

namespace wolvrix::lib::transform::simplify {

using namespace core;
using partition::LocalExpression;
using partition::LocalMember;
using partition::LocalSelect;
namespace op = dialect::grh::op;

namespace {

constexpr std::int32_t unknownWidth = std::numeric_limits<std::int32_t>::max();
constexpr std::int32_t maxKnownBits = 4096;

bool supportsKnownBits(const Graph& graph, ValueId value)
{
    return scalarLogic(graph, value) && graph.valueWidth(value) <= maxKnownBits;
}

bool sameNativeType(const Graph& graph, ValueId first, ValueId second)
{
    return nativeScalar(graph, first) && nativeScalar(graph, second) &&
           graph.valueWidth(first) == graph.valueWidth(second) &&
           graph.valueSigned(first) == graph.valueSigned(second);
}

bool booleanResult(OperationKind kind)
{
    switch (kind) {
    case op::eq: case op::ne: case op::caseEq: case op::caseNe:
    case op::wildcardEq: case op::wildcardNe: case op::lt: case op::le: case op::gt: case op::ge:
    case op::logicAnd: case op::logicOr: case op::logicNot:
    case op::reduceAnd: case op::reduceOr: case op::reduceXor:
    case op::reduceNor: case op::reduceNand: case op::reduceXnor:
        return true;
    default:
        return false;
    }
}

bool commonExpression(OperationKind kind)
{
    if (dialect::grhsim::isWordOperation(kind)) return true;
    if (booleanResult(kind))
        return true;
    switch (kind) {
    case op::constant: case op::assign:
    case op::add: case op::sub: case op::mul: case op::div: case op::mod:
    case op::bitAnd: case op::bitOr: case op::bitXor: case op::bitXnor: case op::bitNot:
    case op::shl: case op::lShr: case op::aShr: case op::mux:
    case op::concat: case op::replicate: case op::sliceStatic: case op::sliceDynamic: case op::sliceArray:
        return true;
    default:
        return false;
    }
}

std::int32_t boundedWidth(int64_t width)
{
    return static_cast<std::int32_t>(std::clamp<int64_t>(width, 0, unknownWidth));
}

std::optional<std::uint64_t> constantBits(const Graph& graph, OperationId operation, ValueId result)
{
    const auto text = readAttribute<std::string>(graph, operation, "constValue");
    if (!text)
        return std::nullopt;
    return localConstantBits(*text, graph.valueWidth(result), graph.valueSigned(result)).getRawPtr()[0];
}

bool envLocalReduceEnabled()
{
    const char* s = std::getenv("GRHSIM_P8_LOCAL_REDUCE");
    if (!s || !*s) return true;
    return std::string_view(s) != "0";
}

std::size_t envLocalReduceMinFanin()
{
    const char* s = std::getenv("GRHSIM_P8_LOCAL_REDUCE_MIN");
    if (!s || !*s) return 4;
    const std::string_view sv(s);
    std::size_t v = 4;
    if (const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        res.ec == std::errc{} && res.ptr == sv.data() + sv.size() && v >= 2)
        return v;
    return 4;
}

bool envShannonExitEnabled()
{
    const char* s = std::getenv("GRHSIM_P8_SHANNON_EXIT");
    if (!s || !*s) return true;
    return std::string_view(s) != "0";
}

std::size_t envShannonMinCost()
{
    const char* s = std::getenv("GRHSIM_P8_SHANNON_MIN_COST");
    if (!s || !*s) return 40;
    const std::string_view sv(s);
    std::size_t v = 40;
    if (const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        res.ec == std::errc{} && res.ptr == sv.data() + sv.size() && v >= 4)
        return v;
    return 40;
}

std::size_t envShannonColdCost()
{
    const char* s = std::getenv("GRHSIM_P8_SHANNON_COLD_COST");
    if (!s || !*s) return 32;
    const std::string_view sv(s);
    std::size_t v = 32;
    if (const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        res.ec == std::errc{} && res.ptr == sv.data() + sv.size() && v >= 4)
        return v;
    return 32;
}

std::size_t envShannonMaskCost()
{
    const char* s = std::getenv("GRHSIM_P8_SHANNON_MASK_COST");
    if (!s || !*s) return 40;
    const std::string_view sv(s);
    std::size_t v = 40;
    if (const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        res.ec == std::errc{} && res.ptr == sv.data() + sv.size() && v >= 4)
        return v;
    return 40;
}

std::size_t envShannonSharedCost()
{
    const char* s = std::getenv("GRHSIM_P8_SHANNON_SHARED_COST");
    if (!s || !*s) return 40;
    const std::string_view sv(s);
    std::size_t v = 40;
    if (const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        res.ec == std::errc{} && res.ptr == sv.data() + sv.size() && v >= 4)
        return v;
    return 40;
}

std::size_t envShannonTwoSidedMin()
{
    const char* s = std::getenv("GRHSIM_P8_SHANNON_TWO_MIN");
    if (!s || !*s) return 20;
    const std::string_view sv(s);
    std::size_t v = 20;
    if (const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        res.ec == std::errc{} && res.ptr == sv.data() + sv.size() && v >= 4)
        return v;
    return 20;
}

bool isColdPredicate(const Graph& graph, ValueId cond)
{
    const auto def = graph.valueDef(cond);
    if (!def) return false;
    const auto k = graph.opKind(def);
    const auto a = graph.opOperands(def);
    if (k == op::reduceAnd && a.size() == 1 && graph.valueWidth(a[0]) >= 4) return true;
    if (k == op::eq && a.size() == 2 && graph.valueWidth(a[0]) >= 6 &&
        (logicConstant(graph, a[0]).has_value() || logicConstant(graph, a[1]).has_value()))
        return true;
    return false;
}

bool isPureShannonOp(OperationKind kind)
{
    switch (kind) {
    case op::constant: case op::assign:
    case op::add: case op::sub: case op::mul:
    case op::bitAnd: case op::bitOr: case op::bitXor: case op::bitXnor: case op::bitNot:
    case op::logicAnd: case op::logicOr: case op::logicNot:
    case op::reduceAnd: case op::reduceOr: case op::reduceXor:
    case op::reduceNor: case op::reduceNand: case op::reduceXnor:
    case op::eq: case op::ne: case op::caseEq: case op::caseNe:
    case op::lt: case op::le: case op::gt: case op::ge:
    case op::shl: case op::lShr: case op::aShr:
    case op::mux: case op::concat: case op::replicate:
    case op::sliceStatic: case op::sliceDynamic:
        return true;
    default:
        return false;
    }
}

std::size_t shannonOpWeight(const Graph& graph, OperationId opId, ValueId res)
{
    const auto k = graph.opKind(opId);
    if (k == op::constant || k == op::assign) return 0;
    const auto w = graph.valueWidth(res);
    if (w > 64) return 6;
    if (k == op::mul) return 4;
    return 1;
}

} // namespace

std::optional<slang::SVInt> logicConstant(const Graph& graph, ValueId value)
{
    // Keep each intermediate type. A narrowing or signedness change can
    // affect every subsequent extension, even across a node boundary.
    ValueId views[16];
    std::size_t depth = 0;
    while (value && supportsKnownBits(graph, value) && graph.valueWidth(value) > 0) {
        const auto def = graph.valueDef(value);
        if (!def)
            break;
        if (graph.opKind(def) == op::constant) {
            const auto text = readAttribute<std::string>(graph, def, "constValue");
            if (!text)
                break;
            auto bits = localConstantBits(*text, graph.valueWidth(value), graph.valueSigned(value));
            while (depth) {
                bits.setSigned(graph.valueSigned(value));
                value = views[--depth];
                bits = bits.resize(graph.valueWidth(value));
            }
            bits.setSigned(false);
            return bits;
        }
        if (graph.opKind(def) != op::assign || depth == std::size(views) || graph.opOperands(def).size() != 1)
            break;
        views[depth++] = value;
        value = graph.opOperands(def).front();
    }
    return std::nullopt;
}

bool constantZero(const Graph& graph, ValueId value)
{
    const auto bits = logicConstant(graph, value);
    return bits && !bits->hasUnknown() && !bool(bits->reductionOr());
}

std::optional<bool> unsignedZeroComparison(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    const bool right = kind == op::lt || kind == op::ge;
    if (!right && kind != op::gt && kind != op::le) return std::nullopt;
    const auto args = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    if (args.size() != 2 || results.size() != 1 || !scalarLogic(graph, results[0]) ||
        graph.valueWidth(results[0]) != 1 || !scalarLogic(graph, args[0]) || !scalarLogic(graph, args[1]) ||
        (graph.valueSigned(args[0]) && graph.valueSigned(args[1])) ||
        !constantZero(graph, args[right ? 1 : 0])) return std::nullopt;
    return kind == op::ge || kind == op::le;
}

bool constantEnable(const Graph& graph, ValueId value)
{
    const auto bits = logicConstant(graph, value);
    return bits && bool(bits->reductionOr());
}

bool removableLocally(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    return kind != fixedPoint && (partition::isRead(kind) || operationEffect(graph, operation) == OpEffect::Pure);
}

std::size_t LocalRules::guardOf(std::size_t member) const
{
    return guards_.empty() ? partition::noNode : guards_[member];
}

bool LocalRules::sameRegion(std::size_t first, std::size_t second) const
{
    return expressionRegion(first) == expressionRegion(second);
}

std::size_t LocalRules::expressionRegion(std::size_t member) const
{
    const auto guard = guardOf(member);
    if (guard != partition::noNode)
        return node_.members.size() + 1 + guard;
    return epochs_.empty() ? 0 : epochs_[member];
}

bool LocalRules::availableIn(ValueId value, std::size_t member) const
{
    if (guards_.empty())
        return true;
    const auto producer = positions_->find(graph_.valueDef(plan_.canonical(value)));
    if (producer == positions_->end()) return true;
    const auto from = guardOf(producer->second);
    const auto to = guardOf(member);
    if (from == partition::noNode || from == to) return true;
    // Only a recorded write owner implies the disjunction. In particular,
    // an unguarded expression cannot reuse a conditional assignment.
    if (from < node_.members.size() || to >= node_.members.size() || !plan_.guards) return false;
    const auto& targets = plan_.guards->shared.at(from - node_.members.size()).targets;
    return std::ranges::find(targets, to) != targets.end();
}

void LocalRules::simplifyArrayCreateRead(std::size_t index, std::size_t source, ValueId result,
                                        std::span<const ValueId> args, OperationId create)
{
    const auto elements = graph_.opOperands(create);
    const auto* constant = fact(args[1]);
    std::optional<std::uint64_t> selected = constant ? constant->constant : std::nullopt;
    if (!selected && nativeScalar(graph_, args[1]) && !(retained_ && retained_->contains(args[1]))) {
        const auto def = graph_.valueDef(args[1]);
        if (def && graph_.opKind(def) == op::constant)
            selected = constantBits(graph_, def, args[1]);
    }
    if (!selected || *selected >= elements.size())
        return;
    auto& rewrite = plan_.members[index];
    rewrite.replacement = plan_.canonical(elements[*selected]);
    rewrite.expressionWidth = graph_.valueWidth(result);
    plan_.members[source].omit = true;
    ++stats_.aggregateReads;
}

void LocalRules::importConstants(std::span<const ValueId> args)
{
    for (const auto value : args) {
        if (facts_.contains(value) || (retained_ && retained_->contains(value)) ||
            positions_->contains(graph_.valueDef(value)))
            continue;
        if (auto bits = logicConstant(graph_, value)) {
            Fact fact{partition::noNode, static_cast<int32_t>(bits->getActiveBits())};
            if (bits->getBitWidth() <= 64)
                fact.constant = bits->getRawPtr()[0];
            fact.bits = KnownBits::constant(std::move(*bits));
            facts_.emplace(value, std::move(fact));
        }
    }
}

const LocalRules::Fact* LocalRules::fact(ValueId value) const
{
    const auto found = facts_.find(plan_.canonical(value));
    return found == facts_.end() ? nullptr : &found->second;
}

std::int32_t LocalRules::width(ValueId value) const
{
    if (!scalarLogic(graph_, value))
        return unknownWidth;
    if (const auto* known = fact(value))
        return known->width;
    return graph_.valueWidth(value);
}

bool LocalRules::published(ValueId value) const
{
    return boundaries_.contains(value) || visible_.contains(value) ||
           (retained_ && retained_->contains(value)) ||
           graph_.valueIsOutput(value) || graph_.valueIsInout(value);
}

std::int32_t LocalRules::expressionWidth(OperationId operation, ValueId result, const LocalMember& rewrite,
                                          std::optional<std::uint64_t> constant) const
{
    const auto kind = graph_.opKind(operation);
    const auto args = graph_.opOperands(operation);
    const auto resultWidth = graph_.valueWidth(result);
    if (rewrite.replacement.valid())
        return width(rewrite.replacement);
    if (booleanResult(kind))
        return 1;
    if (kind == op::mux) {
        if (const auto* expression = plan_.expression(rewrite);
            expression && expression->kind == op::mux && expression->parts.empty())
            return std::bit_width(expression->selectConstants[0] | expression->selectConstants[1]);
        switch (rewrite.select) {
        case LocalSelect::MaskTrue: case LocalSelect::MaskFalse:
            return width(rewrite.selectTrue);
        case LocalSelect::OnesTrue: case LocalSelect::OnesFalse:
            // The working mask fills the carrier, including padding bits.
            return resultWidth < 64 ? unknownWidth : resultWidth;
        case LocalSelect::None: break;
        default: return 1;
        }
        const auto onTrue = rewrite.selectTrue.valid() ? rewrite.selectTrue : args[1];
        const auto onFalse = rewrite.selectFalse.valid() ? rewrite.selectFalse : args[2];
        return std::max(width(onTrue), width(onFalse));
    }
    if (constant)
        return std::bit_width(*constant);
    if (partition::isRead(kind))
        return resultWidth; // Stage-two storage is normalized at every state write.
    if (args.empty())
        return unknownWidth;
    const auto first = args.front();
    if (kind == op::sliceStatic && scalarLogic(graph_, first)) {
        const auto low = readAttribute<int64_t>(graph_, operation, "sliceStart").value();
        if (low >= graph_.valueWidth(first) || low <= -static_cast<int64_t>(resultWidth))
            return 0;
        if (low >= 0 && graph_.valueWidth(first) <= 64)
            return boundedWidth(width(first) - low);
        // Negative slices shift the source left. Unsigned assembly preserves its low bits.
        if (low < 0 && graph_.valueWidth(first) <= 64)
            return width(first) == 0 ? 0 : boundedWidth(width(first) - low);
        return unknownWidth;
    }
    if (kind == op::concat || kind == op::replicate) {
        std::int64_t offset = 0;
        std::int32_t bound = 0;
        if (kind == op::replicate && nativeScalar(graph_, first)) {
            const auto repeats = readAttribute<int64_t>(graph_, operation, "rep").value();
            if (repeats <= 0 || width(first) == 0)
                return 0;
            return boundedWidth(width(first) + (repeats - 1) * graph_.valueWidth(first));
        }
        for (auto it = args.rbegin(); it != args.rend(); ++it) {
            if (!nativeScalar(graph_, *it))
                return unknownWidth;
            const auto argWidth = width(*it);
            if (argWidth > 0)
                bound = std::max(bound, boundedWidth(offset + argWidth));
            offset += graph_.valueWidth(*it);
        }
        return bound;
    }
    if (!nativeScalar(graph_, first))
        return unknownWidth;
    const auto firstWidth = width(first);
    const auto negative = graph_.valueSigned(first) && firstWidth >= graph_.valueWidth(first);
    if (kind == op::assign)
        return negative && resultWidth > graph_.valueWidth(first) ? unknownWidth : firstWidth;
    if (kind == op::lShr || kind == op::sliceDynamic || (kind == op::aShr && !negative))
        return firstWidth;
    if (kind == op::shl) {
        if (firstWidth == 0)
            return 0;
        if (const auto* shift = fact(args[1]); shift && shift->constant) {
            const auto limit = std::max(graph_.valueWidth(first), resultWidth);
            if (*shift->constant >= static_cast<std::uint64_t>(limit))
                return 0;
            return boundedWidth(static_cast<int64_t>(firstWidth) + *shift->constant);
        }
        return unknownWidth;
    }
    if (args.size() != 2 || !nativeScalar(graph_, args[1]))
        return unknownWidth;
    const auto second = args[1];
    const auto secondWidth = width(second);
    const bool signedOperands = graph_.valueSigned(first) && graph_.valueSigned(second);
    const bool secondNegative = graph_.valueSigned(second) && secondWidth >= graph_.valueWidth(second);
    const auto left = signedOperands && negative ? unknownWidth : firstWidth;
    const auto right = signedOperands && secondNegative ? unknownWidth : secondWidth;
    switch (kind) {
    case op::bitAnd: return std::min(left, right);
    case op::bitOr: case op::bitXor: return std::max(left, right);
    case op::add:
        if (left == 0 || right == 0)
            return std::max(left, right);
        return boundedWidth(static_cast<int64_t>(std::max(left, right)) + 1);
    case op::mul:
        if (left == 0 || right == 0)
            return 0;
        return boundedWidth(static_cast<int64_t>(left) + right);
    case op::div: case op::mod:
        return signedOperands && (negative || secondNegative) ? unknownWidth : firstWidth;
    default:
        return unknownWidth;
    }
}

void LocalRules::planSelect(std::size_t index, std::span<const ValueId> args, ValueId result,
                             LocalMember& rewrite)
{
    const auto condition = plan_.canonical(args[0]);
    const auto simplify = [&](ValueId branch, bool onTrue) {
        const auto* known = fact(branch);
        if (!known || known->member == partition::noNode || !sameRegion(index, known->member))
            return ValueId{};
        const auto producer = node_.members[known->member];
        if (graph_.opKind(producer) != op::mux)
            return ValueId{};
        const auto inner = graph_.opOperands(producer);
        if (plan_.canonical(inner[0]) != condition)
            return ValueId{};
        const auto& innerRewrite = plan_.members[known->member];
        if (innerRewrite.replacement || innerRewrite.expression >= 0)
            return ValueId{};
        const auto innerReplacement = onTrue ? innerRewrite.selectTrue : innerRewrite.selectFalse;
        const auto selected = innerRewrite.select == LocalSelect::None && innerReplacement.valid()
            ? innerReplacement : inner[onTrue ? 1 : 2];
        if (!sameNativeType(graph_, branch, selected) || !availableIn(selected, index))
            return ValueId{};
        return selected;
    };
    rewrite.selectTrue = simplify(args[1], true);
    rewrite.selectFalse = simplify(args[2], false);
    if (rewrite.selectTrue.valid() || rewrite.selectFalse.valid())
        ++stats_.selectChains;

    const auto onTrue = rewrite.selectTrue.valid() ? rewrite.selectTrue : args[1];
    const auto onFalse = rewrite.selectFalse.valid() ? rewrite.selectFalse : args[2];
    const auto size = graph_.valueWidth(result);
    if (size < 1 || !nativeScalar(graph_, result) || !nativeScalar(graph_, condition) ||
        !nativeScalar(graph_, onTrue) || !nativeScalar(graph_, onFalse))
        return;

    const auto* trueFact = fact(onTrue);
    const auto* falseFact = fact(onFalse);
    const auto trueConstant = trueFact ? trueFact->constant : std::nullopt;
    const auto falseConstant = falseFact ? falseFact->constant : std::nullopt;
    if (size > 1 || width(onTrue) > 1 || width(onFalse) > 1) {
        const auto ones = UINT64_MAX >> (64 - size);
        if (trueConstant && falseConstant) {
            LocalExpression expression{op::mux};
            expression.selectConstants = {*falseConstant & ones, *trueConstant & ones};
            if (expression.selectConstants[0] == expression.selectConstants[1]) {
                expression.kind = op::constant;
                expression.literal = std::to_string(size) + "'d" + std::to_string(expression.selectConstants[0]);
            } else {
                expression.condition = condition;
            }
            saveLocalExpression(plan_, rewrite, std::move(expression));
            rewrite.selectTrue = {};
        } else if (falseConstant && (*falseConstant == 0 || *falseConstant == ones)) {
            rewrite.select = *falseConstant ? LocalSelect::OnesFalse : LocalSelect::MaskTrue;
            rewrite.selectTrue = onTrue;
        } else if (trueConstant && (*trueConstant == 0 || *trueConstant == ones)) {
            rewrite.select = *trueConstant ? LocalSelect::OnesTrue : LocalSelect::MaskFalse;
            rewrite.selectTrue = onFalse;
        } else {
            return;
        }
    } else if (trueConstant && falseConstant && *trueConstant != *falseConstant) {
        rewrite.select = *trueConstant ? LocalSelect::Condition : LocalSelect::NotCondition;
        rewrite.selectTrue = {};
    } else if (trueConstant) {
        rewrite.select = *trueConstant ? LocalSelect::Or : LocalSelect::AndNot;
        rewrite.selectTrue = onFalse;
    } else if (falseConstant) {
        rewrite.select = *falseConstant ? LocalSelect::OrNot : LocalSelect::And;
        rewrite.selectTrue = onTrue;
    } else {
        return;
    }
    rewrite.selectFalse = {};
    ++stats_.selectLogic;
}

ValueId LocalRules::commonValue(OperationId operation, ValueId result, const Expression& expression)
{
    const auto args = graph_.opOperands(operation);
    auto hash = static_cast<std::size_t>(expression.kind);
    const auto add = [&](std::size_t field) {
        hash ^= field + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    };
    add(expression.width);
    add(expression.isSigned);
    add(std::hash<std::uint64_t>{}(expression.parameter));
    add(OperationIdHash{}(expression.state));
    add(expression.region);
    add(expression.stateVersion);
    for (const auto arg : args)
        add(ValueIdHash{}(plan_.canonical(arg)));
    const auto [first, last] = expressions_.equal_range(hash);
    for (auto candidate = first; candidate != last; ++candidate) {
        const auto& entry = candidate->second;
        if (entry.expression == expression &&
            std::ranges::equal(args, graph_.opOperands(entry.operation), [&](ValueId left, ValueId right) {
                return plan_.canonical(left) == plan_.canonical(right);
            }))
            return entry.result;
    }
    expressions_.emplace(hash, AvailableExpression{expression, operation, result});
    return {};
}

KnownBits LocalRules::bits(ValueId value) const
{
    if (const auto* known = fact(value); known && known->bits)
        return *known->bits;
    return KnownBits(graph_.valueWidth(value));
}

std::optional<KnownBits> LocalRules::knownResult(OperationId operation, ValueId result,
                                                  const LocalMember& rewrite) const
{
    const auto kind = graph_.opKind(operation);
    const auto args = graph_.opOperands(operation);
    const auto size = graph_.valueWidth(result);
    const auto zero = [&] { return KnownBits::constant(slang::SVInt(size, 0, false)); };
    const auto boolean = [&](std::optional<bool> value) -> KnownBits {
        if (value)
            return KnownBits::constant(slang::SVInt(size, *value, false));
        return KnownBits(1).resize(size);
    };
    if (rewrite.replacement)
        return bits(rewrite.replacement);
    if (kind == op::constant)
        return KnownBits::constant(localConstantBits(
            readAttribute<std::string>(graph_, operation, "constValue").value(),
            size, graph_.valueSigned(result)));
    if (args.empty() || !std::ranges::all_of(args, [&](ValueId arg) { return supportsKnownBits(graph_, arg); }))
        return std::nullopt;

    const auto first = args.front();
    if (kind == op::assign)
        return bits(first).resize(size, graph_.valueSigned(first));
    if (kind == op::bitNot) {
        auto value = bits(first);
        if (size <= graph_.valueWidth(first))
            return KnownBits{std::move(value.one), std::move(value.zero)}.resize(size);
        return std::nullopt;
    }
    if (kind == op::sliceStatic)
        return bits(first).slice(readAttribute<int64_t>(graph_, operation, "sliceStart").value(), size);
    if (kind == dialect::grhsim::op::popcount)
        return KnownBits(std::bit_width(unsigned(graph_.valueWidth(first)))).resize(size);
    if (kind == dialect::grhsim::op::ctz || kind == dialect::grhsim::op::clz) {
        auto bound = KnownBits(std::max<int>(1, std::bit_width(unsigned(graph_.valueWidth(first) - 1)))).resize(size);
        bound.zero &= bits(args[1]).zero;
        return bound;
    }
    if (kind == dialect::grhsim::op::oneHotMux) {
        auto known = zero();
        for (auto arg : args.subspan(1)) known.zero &= bits(arg).zero;
        return known;
    }
    if (kind == dialect::grhsim::op::bitpack) {
        auto packed = zero();
        int offset = 0;
        for (auto arg : args) {
            auto part = bits(arg);
            const auto end = offset + graph_.valueWidth(arg);
            packed.zero.set(end - 1, offset, part.zero);
            packed.one.set(end - 1, offset, part.one);
            offset = end;
        }
        return packed;
    }
    if (kind == op::concat) {
        auto resultBits = zero();
        int offset = 0;
        for (auto it = args.rbegin(); it != args.rend() && offset < size; ++it) {
            const auto partWidth = std::min(graph_.valueWidth(*it), size - offset);
            const auto part = bits(*it).resize(partWidth);
            resultBits.zero.set(offset + partWidth - 1, offset, part.zero);
            resultBits.one.set(offset + partWidth - 1, offset, part.one);
            offset += partWidth;
        }
        return resultBits;
    }
    if (kind == op::mux) {
        const auto onTrue = bits(args[1]).resize(size);
        const auto onFalse = bits(args[2]).resize(size);
        if (const auto test = bits(first).truth())
            return *test ? onTrue : onFalse;
        return KnownBits{onTrue.zero & onFalse.zero, onTrue.one & onFalse.one};
    }
    if (kind == op::logicNot || kind == op::reduceOr || kind == op::reduceNor) {
        auto test = bits(first).truth();
        if (test && kind != op::reduceOr)
            test = !*test;
        return boolean(test);
    }
    if (kind == op::reduceAnd || kind == op::reduceNand) {
        const auto value = bits(first);
        if (bool(value.zero.reductionOr()))
            return boolean(kind == op::reduceNand);
        if (bool(value.one.reductionAnd()))
            return boolean(kind == op::reduceAnd);
        return boolean(std::nullopt);
    }
    if (args.size() != 2)
        return booleanResult(kind) ? std::optional<KnownBits>(boolean(std::nullopt)) : std::nullopt;
    const auto second = args[1];
    const auto sign = graph_.valueSigned(first) && graph_.valueSigned(second);
    if (kind == op::bitAnd || kind == op::bitOr || kind == op::bitXor || kind == op::bitXnor)
        return localBitwise(kind, bits(first).resize(size, sign), bits(second).resize(size, sign));
    if (kind == op::shl || kind == op::lShr || kind == op::aShr || kind == op::sliceDynamic) {
        const auto shift = bits(second);
        if (!shift.complete())
            return std::nullopt;
        const auto sourceWidth = graph_.valueWidth(first);
        const auto width = kind == op::shl ? std::max(sourceWidth, size) : sourceWidth;
        const auto amount = std::min<uint64_t>(shift.one.as<uint64_t>().value_or(UINT64_MAX), width);
        const auto source = bits(first).resize(width);
        if (kind == op::shl)
            return KnownBits{~((~source.zero).shl(amount)), source.one.shl(amount)}.resize(size);
        if (kind != op::aShr || !graph_.valueSigned(first))
            return KnownBits{~((~source.zero).lshr(amount)), source.one.lshr(amount)}.resize(size);
        const auto arithmetic = [&](const slang::SVInt& value) {
            auto shifted = value;
            // Keep at least the original sign bit when saturating the amount.
            shifted.setSigned(true);
            shifted = shifted.ashr(std::min<uint64_t>(amount, width - 1));
            shifted.setSigned(false);
            return shifted;
        };
        return KnownBits{arithmetic(source.zero), arithmetic(source.one)}.resize(size, true);
    }
    if (kind == op::logicAnd || kind == op::logicOr) {
        const auto a = bits(first).truth();
        const auto b = bits(second).truth();
        if (kind == op::logicAnd) {
            if ((a && !*a) || (b && !*b))
                return boolean(false);
            return boolean(a && b ? std::optional<bool>(*a && *b) : std::nullopt);
        }
        if ((a && *a) || (b && *b))
            return boolean(true);
        return boolean(a && b ? std::optional<bool>(*a || *b) : std::nullopt);
    }
    if (!booleanResult(kind))
        return std::nullopt;
    const auto compareWidth = std::max(graph_.valueWidth(first), graph_.valueWidth(second));
    const auto a = bits(first).resize(compareWidth, sign);
    const auto b = bits(second).resize(compareWidth, sign);
    switch (kind) {
    case op::eq: case op::caseEq: case op::wildcardEq:
    case op::ne: case op::caseNe: case op::wildcardNe: {
        const bool equal = kind == op::eq || kind == op::caseEq || kind == op::wildcardEq;
        if (plan_.canonical(first) == plan_.canonical(second))
            return boolean(equal);
        if (bool(((a.zero & b.one) | (a.one & b.zero)).reductionOr()))
            return boolean(!equal);
        if (a.complete() && b.complete())
            return boolean(equal);
        return boolean(std::nullopt);
    }
    case op::lt: case op::le: case op::gt: case op::ge: {
        if (!a.complete() || !b.complete())
            return boolean(std::nullopt);
        auto left = a.one;
        auto right = b.one;
        left.setSigned(sign);
        right.setSigned(sign);
        if (kind == op::lt) return boolean(bool(left < right));
        if (kind == op::le) return boolean(bool(left <= right));
        if (kind == op::gt) return boolean(bool(left > right));
        return boolean(bool(left >= right));
    }
    default:
        return std::nullopt;
    }
}

std::int32_t LocalRules::knownExpressionWidth(OperationId operation, ValueId result) const
{
    const auto kind = graph_.opKind(operation);
    if (kind != op::bitAnd && kind != op::bitOr && kind != op::bitXor)
        return unknownWidth;
    const auto args = graph_.opOperands(operation);
    if (!nativeScalar(graph_, args[0]) || !nativeScalar(graph_, args[1]))
        return unknownWidth;
    const auto size = std::max({graph_.valueWidth(result), graph_.valueWidth(args[0]), graph_.valueWidth(args[1])});
    const bool sign = graph_.valueSigned(args[0]) && graph_.valueSigned(args[1]);
    if (sign)
        return unknownWidth;
    const auto output = localBitwise(kind, bits(args[0]).resize(size), bits(args[1]).resize(size));
    return size - output.zero.countLeadingOnes();
}

ValueId LocalRules::knownIdentity(OperationId operation, ValueId result) const
{
    const auto kind = graph_.opKind(operation);
    const auto args = graph_.opOperands(operation);
    if (kind != op::mux && kind != op::bitAnd && kind != op::bitOr && kind != op::bitXor)
        return {};
    if (!std::ranges::all_of(args, [&](ValueId arg) { return scalarLogic(graph_, arg); }))
        return {};
    const auto sameType = [&](ValueId arg) {
        return graph_.valueWidth(arg) == graph_.valueWidth(result) &&
               graph_.valueSigned(arg) == graph_.valueSigned(result);
    };
    if (kind == op::mux) {
        const auto condition = bits(args[0]).truth();
        if (!condition)
            return {};
        const auto selected = args[*condition ? 1 : 2];
        return sameType(selected) ? plan_.canonical(selected) : ValueId{};
    }
    const auto size = graph_.valueWidth(result);
    const auto sign = graph_.valueSigned(args[0]) && graph_.valueSigned(args[1]);
    for (std::size_t index = 0; index < 2; ++index) {
        if (!sameType(args[index]))
            continue;
        const auto constant = bits(args[1 - index]).resize(size, sign);
        // Change each bit only where the other input is not the identity.
        if (!constant.complete())
            continue;
        const auto value = bits(args[index]);
        if ((kind == op::bitAnd && bool((value.zero | constant.one).reductionAnd())) ||
            (kind == op::bitOr && bool((value.one | constant.zero).reductionAnd())) ||
            (kind == op::bitXor && !bool(constant.one.reductionOr())))
            return plan_.canonical(args[index]);
    }
    return {};
}

void LocalRules::planWideSlice(std::size_t index, OperationId operation, ValueId result, LocalMember& rewrite)
{
    if (graph_.opKind(operation) != op::sliceStatic)
        return;
    const auto value = graph_.opOperands(operation).front();
    if (!scalarLogic(graph_, value) || graph_.valueWidth(value) <= 64 || published(value))
        return;
    const auto* source = fact(value);
    if (!source || source->member == partition::noNode || !sameRegion(source->member, index))
        return;
    const auto& sourceRewrite = plan_.members[source->member];
    if (sourceRewrite.omit || sourceRewrite.replacement || sourceRewrite.expression >= 0 ||
        sourceRewrite.select != LocalSelect::None)
        return;
    const auto users = graph_.valueUsers(value);
    if (users.size() != 1 || users.front().operation != operation)
        return;
    const auto low = readAttribute<int64_t>(graph_, operation, "sliceStart").value();
    const auto size = graph_.valueWidth(result);
    if (low < 0 || low >= graph_.valueWidth(value) || size > graph_.valueWidth(value) - low)
        return;
    const auto producer = node_.members[source->member];
    const auto kind = graph_.opKind(producer);
    const auto args = graph_.opOperands(producer);
    if (!std::ranges::all_of(args, [&](ValueId arg) {
            return scalarLogic(graph_, arg) && availableIn(arg, index);
        }))
        return;
    LocalExpression expression{kind};
    if (kind == op::concat) {
        int64_t offset = 0;
        // If exactly one operand provides the entire slice, no reassembly is needed.
        for (auto it = args.rbegin(); it != args.rend(); ++it) {
            const auto operandWidth = graph_.valueWidth(*it);
            if (offset <= low && low + size <= offset + operandWidth) {
                expression.parts.push_back({plan_.canonical(*it), static_cast<int32_t>(low - offset), size});
                break;
            }
            offset += operandWidth;
        }
        if (expression.parts.empty())
            return;
    } else {
        // Pushing a nonzero shift through a binary operation would duplicate it.
        if (kind != op::bitNot && (low != 0 ||
            (kind != op::bitAnd && kind != op::bitOr && kind != op::bitXor &&
             kind != op::bitXnor && kind != op::mux)))
            return;
        const auto inputs = kind == op::mux ? args.subspan(1) : args;
        if (std::ranges::any_of(inputs, [&](ValueId arg) { return graph_.valueWidth(arg) < low + size; }))
            return;
        if (kind == op::mux)
            expression.condition = plan_.canonical(args.front());
        for (const auto arg : inputs)
            expression.parts.push_back({plan_.canonical(arg), static_cast<int32_t>(low), size});
    }
    saveLocalExpression(plan_, rewrite, std::move(expression));
    plan_.members[source->member].omit = true;
    ++stats_.wideSlices;
}

void LocalRules::reserve(std::size_t members)
{
    facts_.reserve(members);
    if (options_.cse || options_.loads)
        expressions_.reserve(members);
}

void LocalRules::simplifyMember(std::size_t index, OperationId operation, OperationKind kind,
                                ValueId result, std::span<const ValueId> args, bool native)
{
    const auto constant = native && kind == op::constant
        ? constantBits(graph_, operation, result) : std::nullopt;
    if (native && options_.cse && commonExpression(kind)) {
        auto& rewrite = plan_.members[index];
        if (kind == op::assign && sameNativeType(graph_, args.front(), result) && availableIn(args.front(), index)) {
            rewrite.replacement = plan_.canonical(args.front());
            ++stats_.copy;
        } else if (kind != op::constant || constant) {
            Expression expression{kind, graph_.valueWidth(result), graph_.valueSigned(result), 0, {}};
            expression.region = expressionRegion(index);
            if (constant)
                expression.parameter = *constant;
            else if (kind == op::sliceStatic)
                expression.parameter = readAttribute<int64_t>(graph_, operation, "sliceStart").value();
            else if (kind == op::replicate)
                expression.parameter = readAttribute<int64_t>(graph_, operation, "rep").value();
            rewrite.replacement = commonValue(operation, result, expression);
            if (rewrite.replacement.valid())
                ++stats_.cse;
        }
    }
    simplifyExpression(index, operation, result, args, native, constant);
}

void LocalRules::simplifyReadResult(std::size_t index, OperationId operation, ValueId result,
                                    std::span<const ValueId> args, bool native)
{
    simplifyExpression(index, operation, result, args, native, std::nullopt);
}

void LocalRules::simplifyExpression(std::size_t index, OperationId operation, ValueId result,
                                    std::span<const ValueId> args, bool native,
                                    std::optional<std::uint64_t> constant)
{
    auto& rewrite = plan_.members[index];
    const auto kind = graph_.opKind(operation);
    if (rewrite.replacement.valid() && !published(result)) {
        if (core::detail::firrtlProvenanceEnabled()) {
            if (const auto common = graph_.valueDef(rewrite.replacement))
                plan_.provenanceAliases[common].push_back(operation);
        }
        rewrite.omit = true;
        plan_.aliases.emplace(result, rewrite.replacement);
        return;
    }
    const auto resultWidth = graph_.valueWidth(result);
    std::optional<KnownBits> known;
    if (options_.knownBits && supportsKnownBits(graph_, result)) {
        if (constant)
            known = KnownBits::constant(slang::SVInt(resultWidth, *constant, false));
        else
            known = knownResult(operation, result, rewrite);
    }
    if (known && !rewrite.replacement.valid() && kind != op::constant) {
        const auto activeBits = known->one.getActiveBits();
        if (activeBits <= 64 && known->complete()) {
            LocalExpression expression{op::constant};
            expression.literal = known->one.toString(slang::LiteralBase::Hex, true, resultWidth);
            saveLocalExpression(plan_, rewrite, std::move(expression));
            if (kind == op::mux)
                ++stats_.knownSelects;
            else
                ++stats_.knownConstants;
        } else if (const auto replacement = knownIdentity(operation, result)) {
            rewrite.replacement = replacement;
            if (kind == op::mux)
                ++stats_.knownSelects;
            else
                ++stats_.knownIdentities;
        }
    }
    if (options_.wideSlices && rewrite.expression < 0 && !rewrite.replacement)
        planWideSlice(index, operation, result, rewrite);
    if (native && options_.selects && kind == op::mux && !rewrite.replacement && rewrite.expression < 0)
        planSelect(index, args, result, rewrite);

    auto bound = native ? expressionWidth(operation, result, rewrite, constant) : resultWidth;
    if (const auto* expression = plan_.expression(rewrite); expression && expression->kind == op::constant) {
        bound = known ? static_cast<int32_t>(known->one.getActiveBits())
                      : static_cast<int32_t>(std::bit_width(expression->selectConstants[0]));
    } else if (known && native && options_.widths && bound > resultWidth &&
               !rewrite.replacement && rewrite.expression < 0) {
        const auto knownBound = knownExpressionWidth(operation, result);
        if (knownBound <= resultWidth) {
            bound = knownBound;
            ++stats_.knownMasks;
        }
    }
    if (native && options_.widths && bound <= resultWidth)
        rewrite.expressionWidth = bound;
    auto knownConstant = constant;
    if (rewrite.replacement.valid()) {
        if (const auto* source = fact(rewrite.replacement))
            knownConstant = source->constant;
    }
    const auto normalized = known ? resultWidth - static_cast<int32_t>(known->zero.countLeadingOnes()) : resultWidth;
    facts_.emplace(result, Fact{index, std::min(bound, normalized), knownConstant, std::move(known)});
}

void LocalRules::foldPriorityRun(std::size_t index, ValueId result)
{
    if (!nativeScalar(graph_, result) || graph_.valueWidth(result) < 1 || graph_.valueSigned(result)) return;
    LocalExpression expression{op::mux};
    auto member = index;
    while (expression.parts.size() < 64) {
        const auto operation = node_.members[member];
        const auto& original = plan_.members[member];
        if (original.omit || original.replacement || original.expression >= 0 ||
            graph_.opKind(operation) != op::mux || !sameRegion(index, member)) break;
        const auto args = graph_.opOperands(operation);
        if (args.size() != 3 || graph_.opResults(operation).size() != 1) break;
        const auto* literal = fact(args[1]);
        if (!literal || !literal->constant || !sameNativeType(graph_, result, args[1]) ||
            !sameNativeType(graph_, result, args[2]) || graph_.valueWidth(args[0]) != 1 ||
            !nativeScalar(graph_, args[0]) || !availableIn(args[0], index) || !availableIn(args[2], index)) break;
        if (expression.parts.empty()) expression.selectConstants[1] = *literal->constant;
        else if (expression.selectConstants[1] != *literal->constant) break;
        expression.parts.push_back({plan_.canonical(args[0]), 0, 1});
        expression.priorityFallback = plan_.canonical(args[2]);
        const auto* next = fact(args[2]);
        if (!next || next->member >= member || args[2] != expression.priorityFallback ||
            published(args[2]) || graph_.valueUsers(args[2]).size() != 1) break;
        member = next->member;
    }
    if (expression.parts.size() < 4) return;
    auto& rewrite = plan_.members[index];
    rewrite.selectTrue = {};
    rewrite.selectFalse = {};
    rewrite.select = LocalSelect::None;
    rewrite.expressionWidth = options_.widths ? graph_.valueWidth(result) : -1;
    ++stats_.selectChains;
    saveLocalExpression(plan_, rewrite, std::move(expression));
}

void LocalRules::foldAssemblyReduction(std::size_t index, ValueId result, const LocalValueSet& used)
{
    if (!envLocalReduceEnabled()) return;
    if (!nativeScalar(graph_, result) || graph_.valueWidth(result) != 1 || graph_.valueSigned(result))
        return;

    const auto operation = node_.members[index];
    const auto kind = graph_.opKind(operation);
    const auto args = graph_.opOperands(operation);

    bool isAnd = false;
    bool isXor = false;
    bool invert = false;
    ValueId source{};

    if (kind == op::reduceOr && args.size() == 1) {
        isAnd = false; invert = false; source = args[0];
    } else if (kind == op::reduceNor && args.size() == 1) {
        isAnd = false; invert = true; source = args[0];
    } else if (kind == op::reduceAnd && args.size() == 1) {
        isAnd = true; invert = false; source = args[0];
    } else if (kind == op::reduceNand && args.size() == 1) {
        isAnd = true; invert = true; source = args[0];
    } else if (kind == op::reduceXor && args.size() == 1) {
        isXor = true; invert = false; source = args[0];
    } else if (kind == op::reduceXnor && args.size() == 1) {
        isXor = true; invert = true; source = args[0];
    } else if ((kind == op::eq || kind == op::ne) && args.size() == 2) {
        if (!scalarLogic(graph_, args[0]) || !scalarLogic(graph_, args[1]) ||
            graph_.valueSigned(args[0]) || graph_.valueSigned(args[1]) ||
            graph_.valueWidth(args[0]) != graph_.valueWidth(args[1]))
            return;
        auto matchConst = [&](ValueId candidate, ValueId litVal) -> bool {
            const auto lit = logicConstant(graph_, litVal);
            if (!lit || lit->hasUnknown()) return false;
            if (!static_cast<bool>(lit->reductionOr())) {
                isAnd = false;
                invert = (kind == op::eq);
                source = candidate;
                return true;
            }
            if (static_cast<bool>(lit->reductionAnd())) {
                isAnd = true;
                invert = (kind == op::ne);
                source = candidate;
                return true;
            }
            return false;
        };
        if (!matchConst(args[0], args[1]) && !matchConst(args[1], args[0]))
            return;
    } else {
        return;
    }

    if (!source || !scalarLogic(graph_, source) || graph_.valueSigned(source))
        return;
    const auto sourceWidth = graph_.valueWidth(source);
    const auto minFanin = envLocalReduceMinFanin();
    if (sourceWidth < static_cast<std::int32_t>(minFanin) || sourceWidth > 1024)
        return;

    auto canFlattenConcat = [&](ValueId val, OperationId expectedUser) -> const Fact* {
        if (!val || !scalarLogic(graph_, val) || graph_.valueSigned(val))
            return nullptr;
        if (plan_.canonical(val) != val)
            return nullptr;
        if (used.contains(val) || published(val) || (retained_ && retained_->contains(val)))
            return nullptr;
        const auto users = graph_.valueUsers(val);
        if (users.size() != 1 || users.front().operation != expectedUser)
            return nullptr;
        const auto* srcFact = fact(val);
        if (!srcFact || srcFact->member == partition::noNode || srcFact->member >= index ||
            !sameRegion(srcFact->member, index))
            return nullptr;
        const auto& srcRewrite = plan_.members[srcFact->member];
        if (srcRewrite.omit || srcRewrite.replacement || srcRewrite.expression >= 0 ||
            srcRewrite.select != LocalSelect::None)
            return nullptr;
        if (graph_.opKind(node_.members[srcFact->member]) != op::concat)
            return nullptr;
        return srcFact;
    };

    const auto* rootFact = canFlattenConcat(source, operation);
    if (!rootFact)
        return;

    std::vector<ValueId> rawLeaves;
    rawLeaves.reserve(static_cast<std::size_t>(sourceWidth));
    constexpr std::size_t kMaxDepth = 16;
    constexpr std::size_t kMaxLeaves = 1024;

    auto collectLeaves = [&](auto&& self, const Fact* concatFact, std::size_t depth) -> bool {
        if (depth > kMaxDepth) return false;
        const auto concatOp = node_.members[concatFact->member];
        const auto cArgs = graph_.opOperands(concatOp);
        if (cArgs.empty()) return false;
        for (const auto arg : cArgs) {
            if (!scalarLogic(graph_, arg) || graph_.valueSigned(arg))
                return false;
            const auto w = graph_.valueWidth(arg);
            if (w == 1) {
                if (rawLeaves.size() >= kMaxLeaves || !availableIn(arg, index))
                    return false;
                rawLeaves.push_back(arg);
            } else if (w > 1) {
                const auto* subFact = canFlattenConcat(arg, concatOp);
                if (!subFact) return false;
                if (!self(self, subFact, depth + 1)) return false;
            } else {
                return false;
            }
        }
        return true;
    };

    if (!collectLeaves(collectLeaves, rootFact, 0))
        return;
    if (rawLeaves.size() < minFanin || rawLeaves.size() > kMaxLeaves)
        return;

    auto& rewrite = plan_.members[index];
    std::vector<ValueId> surviving;
    surviving.reserve(rawLeaves.size());
    LocalValueSet seen;
    seen.reserve(rawLeaves.size());
    std::unordered_map<ValueId, bool, ValueIdHash> xorParity;
    if (isXor) xorParity.reserve(rawLeaves.size());

    for (const auto raw : rawLeaves) {
        const auto leaf = plan_.canonical(raw);
        if (!availableIn(leaf, index))
            return;
        if (const auto* f = fact(leaf); f && f->member != partition::noNode && f->member >= index)
            return;
        std::optional<bool> constBit;
        if (const auto* f = fact(leaf); f && f->constant) {
            constBit = ((*f->constant) & 1ULL) != 0;
        } else if (const auto lit = logicConstant(graph_, leaf); lit && !lit->hasUnknown()) {
            constBit = static_cast<bool>(lit->reductionOr());
        }
        if (constBit.has_value()) {
            if (isXor) {
                if (*constBit) invert = !invert;
                continue;
            }
            if (!isAnd && *constBit) {
                LocalExpression expr{op::constant};
                expr.literal = invert ? "1'h0" : "1'h1";
                rewrite.expressionWidth = options_.widths ? 1 : -1;
                saveLocalExpression(plan_, rewrite, std::move(expr));
                return;
            }
            if (isAnd && !*constBit) {
                LocalExpression expr{op::constant};
                expr.literal = invert ? "1'h1" : "1'h0";
                rewrite.expressionWidth = options_.widths ? 1 : -1;
                saveLocalExpression(plan_, rewrite, std::move(expr));
                return;
            }
            continue;
        }
        if (isXor) {
            xorParity[leaf] = !xorParity[leaf];
            if (seen.insert(leaf).second)
                surviving.push_back(leaf);
        } else if (seen.insert(leaf).second) {
            surviving.push_back(leaf);
        }
    }

    if (isXor) {
        std::vector<ValueId> oddLeaves;
        oddLeaves.reserve(surviving.size());
        for (const auto leaf : surviving) {
            if (xorParity[leaf]) oddLeaves.push_back(leaf);
        }
        surviving = std::move(oddLeaves);
    }

    if (surviving.empty()) {
        LocalExpression expr{op::constant};
        expr.literal = (isXor ? invert : (isAnd ^ invert)) ? "1'h1" : "1'h0";
        rewrite.expressionWidth = options_.widths ? 1 : -1;
        saveLocalExpression(plan_, rewrite, std::move(expr));
        return;
    }

    if (surviving.size() == 1 && !invert && sameNativeType(graph_, result, surviving.front()) &&
        width(surviving.front()) <= 1) {
        rewrite.replacement = surviving.front();
        rewrite.expressionWidth = options_.widths ? 1 : -1;
        return;
    }

    const auto redKind = isXor ? (invert ? op::reduceXnor : op::reduceXor)
                               : (isAnd ? (invert ? op::reduceNand : op::reduceAnd)
                                        : (invert ? op::reduceNor : op::reduceOr));
    LocalExpression expr{redKind};
    expr.parts.reserve(surviving.size());
    for (const auto leaf : surviving)
        expr.parts.push_back({leaf, 0, 1});
    rewrite.expressionWidth = options_.widths ? 1 : -1;
    saveLocalExpression(plan_, rewrite, std::move(expr));
}

void LocalRules::foldShannonMux(std::size_t index, ValueId result, const LocalValueSet& used,
                                std::uint32_t sharedCondCount)
{
    if (!envShannonExitEnabled()) return;
    if (!scalarLogic(graph_, result)) return;
    const auto operation = node_.members[index];
    if (graph_.opKind(operation) != op::mux) return;
    const auto args = graph_.opOperands(operation);
    if (args.size() != 3) return;
    const ValueId cond = plan_.canonical(args[0]);
    if (!nativeScalar(graph_, cond) || graph_.valueWidth(cond) != 1 || graph_.valueSigned(cond))
        return;
    if (!availableIn(cond, index)) return;
    if (!scalarLogic(graph_, args[1]) || !scalarLogic(graph_, args[2])) return;
    if (!graph_.sameValueType(result, args[1]) || !graph_.sameValueType(result, args[2])) return;

    const std::size_t minCost = envShannonMinCost();
    const std::size_t minColdCost = envShannonColdCost();
    const std::size_t minMaskCost = envShannonMaskCost();
    const std::size_t minSharedCost = envShannonSharedCost();
    const bool coldTrue = isColdPredicate(graph_, cond);
    const auto selKind = plan_.members[index].select;
    const bool isZeroMaskTrue = (selKind == LocalSelect::MaskTrue || selKind == LocalSelect::And);
    const bool isZeroMaskFalse = (selKind == LocalSelect::MaskFalse || selKind == LocalSelect::AndNot);
    constexpr std::size_t kMaxConeOps = 128;

    struct Candidate {
        int armIdx = 0; // 1 = true arm, 2 = false arm
        ValueId armVal{};
        ValueId fallbackVal{};
        std::size_t cost = 0;
        std::vector<std::size_t> members;
        std::vector<ValueId> extLeaves;
    };

    auto tryArm = [&](int armIdx, std::size_t threshold) -> Candidate {
        Candidate best;
        const ValueId rawArm = args[static_cast<std::size_t>(armIdx)];
        const ValueId fallback = plan_.canonical(args[static_cast<std::size_t>(3 - armIdx)]);
        if (!availableIn(fallback, index)) return best;
        if (plan_.canonical(rawArm) != rawArm) return best;
        if (rawArm == cond || rawArm == fallback) return best;
        if (used.contains(rawArm) || published(rawArm) || (retained_ && retained_->contains(rawArm)))
            return best;

        auto eligibleMember = [&](ValueId v) -> const Fact* {
            if (!v || !scalarLogic(graph_, v) || graph_.valueWidth(v) > 256 || plan_.canonical(v) != v) return nullptr;
            if (used.contains(v) || published(v) || (retained_ && retained_->contains(v))) return nullptr;
            const auto* f = fact(v);
            if (!f || f->member == partition::noNode || f->member >= index ||
                !sameRegion(f->member, index))
                return nullptr;
            const auto& m = plan_.members[f->member];
            if (m.omit || m.replacement || m.expression >= 0 || m.select != LocalSelect::None || m.hasProgSynth())
                return nullptr;
            const auto opId = node_.members[f->member];
            if (!isPureShannonOp(graph_.opKind(opId)) || graph_.opResults(opId).size() != 1)
                return nullptr;
            return f;
        };

        const auto* rootFact = eligibleMember(rawArm);
        if (!rootFact) return best;

        // Bounded backward discovery of candidate internal ops (handles internal DAG diamonds too).
        std::unordered_set<OperationId, OperationIdHash> candOps;
        std::vector<std::size_t> candMembers;
        std::vector<std::size_t> queue{rootFact->member};
        candOps.insert(node_.members[rootFact->member]);
        candMembers.push_back(rootFact->member);

        for (std::size_t q = 0; q < queue.size() && candMembers.size() < kMaxConeOps; ++q) {
            const auto mIdx = queue[q];
            const auto mOp = node_.members[mIdx];
            for (const auto a : graph_.opOperands(mOp)) {
                const auto* af = eligibleMember(a);
                if (!af) continue;
                const auto aOp = node_.members[af->member];
                if (candOps.insert(aOp).second) {
                    candMembers.push_back(af->member);
                    queue.push_back(af->member);
                    if (candMembers.size() >= kMaxConeOps) break;
                }
            }
        }

        // Fixed-point MFFC pruning: drop any op that has a user outside (candOps U {operation}).
        bool pruned = true;
        while (pruned) {
            pruned = false;
            std::vector<std::size_t> nextMembers;
            nextMembers.reserve(candMembers.size());
            for (const auto mIdx : candMembers) {
                const auto mOp = node_.members[mIdx];
                const auto mRes = graph_.opResults(mOp).front();
                bool closed = true;
                for (const auto& u : graph_.valueUsers(mRes)) {
                    if (u.operation != operation && !candOps.contains(u.operation)) {
                        closed = false;
                        break;
                    }
                }
                if (closed && mRes != cond && mRes != fallback) {
                    nextMembers.push_back(mIdx);
                } else {
                    candOps.erase(mOp);
                    pruned = true;
                }
            }
            candMembers = std::move(nextMembers);
        }

        if (!candOps.contains(node_.members[rootFact->member])) return best;
        std::ranges::sort(candMembers);

        // Compute weighted cost and collect deduplicated external leaves.
        std::size_t totalCost = 0;
        LocalValueSet extSeen;
        std::vector<ValueId> extLeaves;
        for (const auto mIdx : candMembers) {
            const auto mOp = node_.members[mIdx];
            const auto mRes = graph_.opResults(mOp).front();
            totalCost += shannonOpWeight(graph_, mOp, mRes);
            for (const auto rawArg : graph_.opOperands(mOp)) {
                const auto def = graph_.valueDef(rawArg);
                if (def && candOps.contains(def)) continue;
                const ValueId leaf = plan_.canonical(rawArg);
                if (!availableIn(leaf, index)) return best;
                if (const auto* lf = fact(leaf); lf && lf->member != partition::noNode && lf->member >= index)
                    return best;
                if (extSeen.insert(leaf).second)
                    extLeaves.push_back(leaf);
            }
        }
        if (totalCost < threshold) return best;

        best.armIdx = armIdx;
        best.armVal = rawArm;
        best.fallbackVal = fallback;
        best.cost = totalCost;
        best.members = std::move(candMembers);
        best.extLeaves = std::move(extLeaves);
        return best;
    };

    // Evaluate both arms with a lower threshold to check for two-sided disjoint Shannon first!
    const std::size_t twoSidedArmMin = envShannonTwoSidedMin();
    const std::size_t probeMin = std::min({twoSidedArmMin, minCost, minColdCost, minMaskCost, minSharedCost});
    Candidate cTrue = tryArm(1, probeMin);
    Candidate cFalse = tryArm(2, probeMin);

    if (cTrue.armIdx != 0 && cFalse.armIdx != 0 &&
        cTrue.cost >= twoSidedArmMin && cFalse.cost >= twoSidedArmMin &&
        cTrue.cost + cFalse.cost >= std::max<std::size_t>(44, twoSidedArmMin * 2 + 4)) {
        // Verify disjointness: neither arm's members overlap or reference the other's internal results.
        std::unordered_set<std::size_t> tSet(cTrue.members.begin(), cTrue.members.end());
        bool disjoint = true;
        for (const auto mIdx : cFalse.members) {
            if (tSet.contains(mIdx)) { disjoint = false; break; }
        }
        if (disjoint) {
            LocalValueSet extSeen;
            std::vector<ValueId> mergedLeaves;
            LocalValueSet tRes, fRes;
            for (const auto mIdx : cTrue.members) tRes.insert(graph_.opResults(node_.members[mIdx]).front());
            for (const auto mIdx : cFalse.members) fRes.insert(graph_.opResults(node_.members[mIdx]).front());
            for (const auto leaf : cTrue.extLeaves) {
                if (fRes.contains(leaf)) { disjoint = false; break; }
                if (extSeen.insert(leaf).second) mergedLeaves.push_back(leaf);
            }
            for (const auto leaf : cFalse.extLeaves) {
                if (tRes.contains(leaf)) { disjoint = false; break; }
                if (extSeen.insert(leaf).second) mergedLeaves.push_back(leaf);
            }
            if (disjoint) {
                auto& rewrite = plan_.members[index];
                rewrite.selectTrue = {};
                rewrite.selectFalse = {};
                rewrite.select = LocalSelect::None;
                rewrite.expressionWidth = -1;

                LocalExpression expr{op::mux};
                expr.condition = cond;
                expr.array = cTrue.armVal;
                expr.priorityFallback = cFalse.armVal;
                expr.readLow = 3; // Two-sided Shannon: part.low==1 -> true arm, part.low==2 -> false arm
                expr.parts.reserve(mergedLeaves.size() + cTrue.members.size() + cFalse.members.size());
                for (const auto leaf : mergedLeaves)
                    expr.parts.push_back({leaf, 0, 0});
                for (const auto mIdx : cTrue.members)
                    expr.parts.push_back({graph_.opResults(node_.members[mIdx]).front(), 1, 0});
                for (const auto mIdx : cFalse.members)
                    expr.parts.push_back({graph_.opResults(node_.members[mIdx]).front(), 2, 0});
                saveLocalExpression(plan_, rewrite, std::move(expr));
                return;
            }
        }
    }

    // One-sided Shannon: apply cold / zero-mask / shared-cond thresholds cleanly.
    std::size_t trueReq = minCost;
    std::size_t falseReq = minCost;
    if (coldTrue) trueReq = std::min(trueReq, minColdCost);
    if (isZeroMaskTrue) trueReq = std::min(trueReq, minMaskCost);
    if (isZeroMaskFalse) falseReq = std::min(falseReq, minMaskCost);
    if (sharedCondCount >= 4) {
        trueReq = std::min(trueReq, minSharedCost);
        falseReq = std::min(falseReq, minSharedCost);
    }
    const bool okTrue = (cTrue.armIdx != 0 && cTrue.cost >= trueReq);
    const bool okFalse = (cFalse.armIdx != 0 && cFalse.cost >= falseReq);
    if (!okTrue && !okFalse) return;
    Candidate& chosen = (okFalse && (!okTrue || cFalse.cost > cTrue.cost)) ? cFalse : cTrue;

    auto& rewrite = plan_.members[index];
    rewrite.selectTrue = {};
    rewrite.selectFalse = {};
    rewrite.select = LocalSelect::None;
    rewrite.expressionWidth = -1;

    LocalExpression expr{op::mux};
    expr.condition = cond;
    expr.priorityFallback = chosen.fallbackVal;
    expr.array = chosen.armVal;
    expr.readLow = chosen.armIdx; // 1 = guard true arm, 2 = guard false arm
    expr.parts.reserve(chosen.extLeaves.size() + chosen.members.size());
    for (const auto leaf : chosen.extLeaves)
        expr.parts.push_back({leaf, 0, 0});
    for (const auto mIdx : chosen.members)
        expr.parts.push_back({graph_.opResults(node_.members[mIdx]).front(), 1, 0});
    saveLocalExpression(plan_, rewrite, std::move(expr));
}

void LocalRules::dropDead()
{
    std::unordered_map<std::uint64_t, std::uint32_t> condCounts;
    if (options_.selects && envShannonExitEnabled() && !core::detail::firrtlProvenanceEnabled()) {
        for (std::size_t i = 0; i < node_.members.size(); ++i) {
            const auto& m = plan_.members[i];
            if (m.omit || m.replacement || m.expression >= 0) continue;
            const auto opId = node_.members[i];
            if (graph_.opKind(opId) != op::mux) continue;
            const auto args = graph_.opOperands(opId);
            if (args.size() != 3) continue;
            const auto cond = plan_.canonical(args[0]);
            const std::uint64_t key =
                (static_cast<std::uint64_t>(expressionRegion(i)) << 32) ^ static_cast<std::uint64_t>(cond.index);
            ++condCounts[key];
        }
    }
    LocalValueSet used;
    for (std::size_t index = node_.members.size(); index-- > 0;) {
        auto& rewrite = plan_.members[index];
        if (rewrite.omit)
            continue;
        const auto operation = node_.members[index];
        const auto results = graph_.opResults(operation);
        if (!results.empty() && std::ranges::none_of(results, [&](ValueId result) {
                return published(result) || used.contains(result);
            }) && removableLocally(graph_, operation)) {
            rewrite.omit = true;
            ++stats_.dead;
            continue;
        }
        if (options_.selects && !rewrite.replacement && rewrite.expression < 0 && results.size() == 1 &&
            graph_.opKind(operation) == op::mux && !core::detail::firrtlProvenanceEnabled()) {
            foldPriorityRun(index, results.front());
            if (!rewrite.replacement && rewrite.expression < 0) {
                const auto args = graph_.opOperands(operation);
                std::uint32_t sharedCnt = 0;
                if (args.size() == 3) {
                    const auto cond = plan_.canonical(args[0]);
                    const std::uint64_t key =
                        (static_cast<std::uint64_t>(expressionRegion(index)) << 32) ^
                        static_cast<std::uint64_t>(cond.index);
                    if (const auto it = condCounts.find(key); it != condCounts.end())
                        sharedCnt = it->second;
                }
                foldShannonMux(index, results.front(), used, sharedCnt);
            }
        }
        if (!rewrite.replacement && rewrite.expression < 0 && results.size() == 1 &&
            !core::detail::firrtlProvenanceEnabled()) {
            const auto k = graph_.opKind(operation);
            if (k == op::reduceOr || k == op::reduceNor || k == op::reduceAnd || k == op::reduceNand ||
                k == op::reduceXor || k == op::reduceXnor || k == op::eq || k == op::ne)
                foldAssemblyReduction(index, results.front(), used);
        }
        localOperands(graph_, plan_, operation, rewrite, [&](ValueId operand) { used.emplace(operand); });
    }
}

void LocalRules::countMaskElisions()
{
    for (std::size_t i = 0; i < node_.members.size(); ++i) {
        const auto& rewrite = plan_.members[i];
        if (rewrite.omit || rewrite.expressionWidth < 0)
            continue;
        const auto results = graph_.opResults(node_.members[i]);
        if (results.size() == 1 && graph_.valueWidth(results.front()) < 64)
            ++stats_.maskElisions;
    }
}

} // namespace wolvrix::lib::transform::simplify
