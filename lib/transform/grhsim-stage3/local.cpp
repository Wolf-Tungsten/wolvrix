#include "transform/grhsim-stage3/local.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim-stage1/stage1.hpp"

#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <bit>
#include <limits>

namespace wolvrix::lib::transform::stage3 {
namespace {

using namespace core;
namespace op = dialect::grh::op;

using ValueSet = std::unordered_set<ValueId, ValueIdHash>;
constexpr std::int32_t unknownWidth = std::numeric_limits<std::int32_t>::max();

bool scalarLogic(const Graph& graph, ValueId value)
{
    return graph.valueType(value) == ValueType::Logic && graph.valueDomain(value) == LogicDomain::TwoState &&
           graph.valueShape(value).empty();
}

bool nativeScalar(const Graph& graph, ValueId value)
{
    return scalarLogic(graph, value) && graph.valueWidth(value) <= 64;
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
    const auto width = graph.valueWidth(result);
    if (*text == "'1")
        return width == 64 ? UINT64_MAX : (std::uint64_t{1} << width) - 1;
    if (*text == "'0" || *text == "x" || *text == "X" || *text == "z" || *text == "Z" ||
        *text == "?" || *text == "'x" || *text == "'X" || *text == "'z" || *text == "'Z")
        return 0;
    auto bits = slang::SVInt::fromString(*text);
    bits.setSigned(graph.valueSigned(result));
    bits = bits.resize(width);
    bits.flattenUnknowns();
    return bits.getRawPtr()[0];
}

struct Fact {
    std::size_t member;
    std::int32_t width;
    std::optional<std::uint64_t> constant;
};

struct Expression {
    OperationKind kind;
    std::int32_t width;
    bool isSigned;
    std::uint64_t parameter;
    OperationId state;

    bool operator==(const Expression&) const = default;
};

struct AvailableExpression {
    Expression expression;
    OperationId operation;
    ValueId result;
};

struct UseCount {
    std::size_t first;
    std::size_t count;
};

struct Uses {
    std::unordered_map<ValueId, std::size_t, ValueIdHash> indexes;
    std::vector<std::pair<ValueId, UseCount>> ordered;

    void add(ValueId value, std::size_t member)
    {
        const auto [found, inserted] = indexes.try_emplace(value, ordered.size());
        if (inserted)
            ordered.emplace_back(value, UseCount{member, 1});
        else
            ++ordered[found->second].second.count;
    }
};

class NodePlanner {
public:
    NodePlanner(const Graph& graph, const stage2::Node& node, const ValueSet& boundaries,
                const ValueSet& visible, const LocalOptions& options)
        : graph_(graph), node_(node), boundaries_(boundaries), visible_(visible), options_(options)
    {}

    std::pair<LocalNode, LocalStats> run();

private:
    std::int32_t width(ValueId value) const;
    const Fact* fact(ValueId value) const;
    bool removable(OperationId operation) const;
    std::int32_t expressionWidth(OperationId operation, ValueId result, const LocalMember& rewrite,
                                 std::optional<std::uint64_t> constant) const;
    ValueId commonValue(OperationId operation, ValueId result, const Expression& expression);
    void planMember(std::size_t index);
    void planSelect(std::span<const ValueId> operands, ValueId result, LocalMember& rewrite);
    template <typename Use>
    void operands(OperationId operation, const LocalMember& rewrite, Use&& use) const;
    void dropDead();
    void planCaches();
    void estimate();
    bool published(ValueId value) const;
    bool persistentOperand(ValueId value) const;
    std::size_t operationCost(OperationId operation, const LocalMember& rewrite, bool baseline) const;

    const Graph& graph_;
    const stage2::Node& node_;
    const ValueSet& boundaries_;
    const ValueSet& visible_;
    const LocalOptions& options_;
    LocalNode plan_;
    LocalStats stats_;
    std::size_t operandLoadsSaved_ = 0;
    std::unordered_map<ValueId, Fact, ValueIdHash> facts_;
    std::unordered_multimap<std::size_t, AvailableExpression> expressions_;
};

const Fact* NodePlanner::fact(ValueId value) const
{
    const auto found = facts_.find(plan_.canonical(value));
    return found == facts_.end() ? nullptr : &found->second;
}

std::int32_t NodePlanner::width(ValueId value) const
{
    if (!scalarLogic(graph_, value))
        return unknownWidth;
    if (const auto* known = fact(value))
        return known->width;
    return graph_.valueWidth(value);
}

bool NodePlanner::published(ValueId value) const
{
    return boundaries_.contains(value) || visible_.contains(value) ||
           graph_.valueIsOutput(value) || graph_.valueIsInout(value);
}

bool NodePlanner::persistentOperand(ValueId value) const
{
    return nativeScalar(graph_, value) && (boundaries_.contains(value) || graph_.valueIsInput(value));
}

bool NodePlanner::removable(OperationId operation) const
{
    const auto kind = graph_.opKind(operation);
    return kind != stage1::fixedPoint && (stage2::isRead(kind) || operationEffect(graph_, operation) == OpEffect::Pure);
}

std::int32_t NodePlanner::expressionWidth(OperationId operation, ValueId result, const LocalMember& rewrite,
                                          std::optional<std::uint64_t> constant) const
{
    const auto kind = graph_.opKind(operation);
    const auto args = graph_.opOperands(operation);
    const auto resultWidth = graph_.valueWidth(result);
    if (rewrite.replacement.valid())
        return width(rewrite.replacement);
    if (rewrite.select != LocalSelect::None || booleanResult(kind))
        return 1;
    if (kind == op::mux) {
        const auto onTrue = rewrite.selectTrue.valid() ? rewrite.selectTrue : args[1];
        const auto onFalse = rewrite.selectFalse.valid() ? rewrite.selectFalse : args[2];
        return std::max(width(onTrue), width(onFalse));
    }
    if (constant)
        return std::bit_width(*constant);
    if (stage2::isRead(kind))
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

void NodePlanner::planSelect(std::span<const ValueId> args, ValueId result, LocalMember& rewrite)
{
    const auto condition = plan_.canonical(args[0]);
    const auto simplify = [&](ValueId branch, bool onTrue) {
        const auto* known = fact(branch);
        if (!known)
            return ValueId{};
        const auto producer = node_.members[known->member];
        if (graph_.opKind(producer) != op::mux)
            return ValueId{};
        const auto inner = graph_.opOperands(producer);
        if (plan_.canonical(inner[0]) != condition)
            return ValueId{};
        const auto& innerRewrite = plan_.members[known->member];
        const auto innerReplacement = onTrue ? innerRewrite.selectTrue : innerRewrite.selectFalse;
        const auto selected = innerRewrite.select == LocalSelect::None && innerReplacement.valid()
            ? innerReplacement : inner[onTrue ? 1 : 2];
        if (!sameNativeType(graph_, branch, selected))
            return ValueId{};
        return selected;
    };
    rewrite.selectTrue = simplify(args[1], true);
    rewrite.selectFalse = simplify(args[2], false);
    if (rewrite.selectTrue.valid() || rewrite.selectFalse.valid())
        ++stats_.selectChains;

    const auto onTrue = rewrite.selectTrue.valid() ? rewrite.selectTrue : args[1];
    const auto onFalse = rewrite.selectFalse.valid() ? rewrite.selectFalse : args[2];
    if (graph_.valueWidth(result) != 1 || !nativeScalar(graph_, condition) ||
        !nativeScalar(graph_, onTrue) || !nativeScalar(graph_, onFalse) ||
        width(onTrue) > 1 || width(onFalse) > 1)
        return;

    const auto* trueFact = fact(onTrue);
    const auto* falseFact = fact(onFalse);
    const auto trueConstant = trueFact ? trueFact->constant : std::nullopt;
    const auto falseConstant = falseFact ? falseFact->constant : std::nullopt;
    if (trueConstant && falseConstant && *trueConstant != *falseConstant) {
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

ValueId NodePlanner::commonValue(OperationId operation, ValueId result, const Expression& expression)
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

void NodePlanner::planMember(std::size_t index)
{
    const auto operation = node_.members[index];
    const auto kind = graph_.opKind(operation);
    const auto args = graph_.opOperands(operation);
    const auto results = graph_.opResults(operation);
    if (results.size() != 1 || !nativeScalar(graph_, results.front()))
        return;
    const auto result = results.front();
    auto& rewrite = plan_.members[index];
    const auto constant = kind == op::constant ? constantBits(graph_, operation, result) : std::nullopt;

    const bool stateRead = stage2::isRead(kind);
    if (stateRead ? options_.loads : options_.cse && commonExpression(kind)) {
        if (kind == op::assign && sameNativeType(graph_, args.front(), result)) {
            rewrite.replacement = plan_.canonical(args.front());
            ++stats_.copy;
        } else if (kind != op::constant || constant) {
            Expression expression{kind, graph_.valueWidth(result), graph_.valueSigned(result), 0, {}};
            if (constant)
                expression.parameter = *constant;
            else if (kind == op::sliceStatic)
                expression.parameter = readAttribute<int64_t>(graph_, operation, "sliceStart").value();
            else if (kind == op::replicate)
                expression.parameter = readAttribute<int64_t>(graph_, operation, "rep").value();
            else if (stage2::isRead(kind))
                expression.state = stage2::stateDeclaration(graph_, operation);
            rewrite.replacement = commonValue(operation, result, expression);
            if (rewrite.replacement.valid()) {
                if (stateRead)
                    ++stats_.loadElisions;
                else
                    ++stats_.cse;
            }
        }
    }

    if (rewrite.replacement.valid() && !published(result)) {
        rewrite.omit = true;
        plan_.aliases.emplace(result, rewrite.replacement);
        return;
    }
    if (options_.selects && kind == op::mux && !rewrite.replacement.valid())
        planSelect(args, result, rewrite);

    const auto bound = expressionWidth(operation, result, rewrite, constant);
    const auto resultWidth = graph_.valueWidth(result);
    if (options_.widths && bound <= resultWidth)
        rewrite.expressionWidth = bound;
    auto knownConstant = constant;
    if (rewrite.replacement.valid()) {
        if (const auto* source = fact(rewrite.replacement))
            knownConstant = source->constant;
    }
    facts_.emplace(result, Fact{index, std::min(bound, resultWidth), knownConstant});
}

template <typename Use>
void NodePlanner::operands(OperationId operation, const LocalMember& rewrite, Use&& use) const
{
    if (rewrite.replacement.valid()) {
        use(plan_.canonical(rewrite.replacement));
        return;
    }
    const auto args = graph_.opOperands(operation);
    if (graph_.opKind(operation) != op::mux || args.size() != 3) {
        for (const auto arg : args)
            use(plan_.canonical(arg));
        return;
    }
    use(plan_.canonical(args.front()));
    if (rewrite.select == LocalSelect::Condition || rewrite.select == LocalSelect::NotCondition)
        return;
    use(plan_.canonical(rewrite.selectTrue.valid() ? rewrite.selectTrue : args[1]));
    if (rewrite.select == LocalSelect::None)
        use(plan_.canonical(rewrite.selectFalse.valid() ? rewrite.selectFalse : args[2]));
}

void NodePlanner::dropDead()
{
    ValueSet used;
    for (std::size_t index = node_.members.size(); index-- > 0;) {
        auto& rewrite = plan_.members[index];
        if (rewrite.omit)
            continue;
        const auto operation = node_.members[index];
        const auto results = graph_.opResults(operation);
        if (!results.empty() && std::ranges::none_of(results, [&](ValueId result) {
                return published(result) || used.contains(result);
            }) && removable(operation)) {
            rewrite.omit = true;
            ++stats_.dead;
            continue;
        }
        operands(operation, rewrite, [&](ValueId operand) { used.emplace(operand); });
    }
}

void NodePlanner::planCaches()
{
    Uses conditionUses;
    for (std::size_t i = 0; i < node_.members.size(); ++i) {
        const auto operation = node_.members[i];
        const auto& rewrite = plan_.members[i];
        if (rewrite.omit || rewrite.replacement.valid() || graph_.opKind(operation) != op::mux)
            continue;
        const auto condition = plan_.canonical(graph_.opOperands(operation).front());
        if (nativeScalar(graph_, condition))
            conditionUses.add(condition, i);
    }
    if (options_.selects) {
        for (const auto& [value, use] : conditionUses.ordered) {
            if (use.count > 1) {
                plan_.conditions.push_back({value, use.first});
                stats_.conditionElisions += use.count - 1;
            }
        }
    }
    if (!options_.loads)
        return;
    Uses loadUses;
    for (std::size_t i = 0; i < node_.members.size(); ++i) {
        const auto operation = node_.members[i];
        const auto& rewrite = plan_.members[i];
        if (rewrite.omit)
            continue;
        const auto condition = options_.selects && !rewrite.replacement.valid() && graph_.opKind(operation) == op::mux
            ? plan_.canonical(graph_.opOperands(operation).front()) : ValueId{};
        bool firstOperand = true;
        operands(operation, rewrite, [&](ValueId operand) {
            if (std::exchange(firstOperand, false) && condition == operand) {
                const auto found = conditionUses.indexes.find(condition);
                if (found != conditionUses.indexes.end() && conditionUses.ordered[found->second].second.first < i) {
                    if (persistentOperand(operand))
                        ++operandLoadsSaved_;
                    return;
                }
            }
            if (persistentOperand(operand))
                loadUses.add(operand, i);
        });
    }
    for (const auto& [value, use] : loadUses.ordered) {
        if (use.count > 1) {
            plan_.loads.push_back({value, use.first});
            stats_.loadElisions += use.count - 1;
            operandLoadsSaved_ += use.count - 1;
        }
    }
}

std::size_t NodePlanner::operationCost(OperationId operation, const LocalMember& rewrite, bool baseline) const
{
    const auto kind = graph_.opKind(operation);
    const auto results = graph_.opResults(operation);
    const auto result = results.empty() ? ValueId{} : results.front();
    std::size_t cost = 1;
    if (result.valid() && (baseline || rewrite.expressionWidth < 0) &&
        nativeScalar(graph_, result) && graph_.valueWidth(result) < 64)
        ++cost;
    if (baseline || !rewrite.replacement.valid()) {
        switch (kind) {
        case op::mux:
            if (baseline || rewrite.select == LocalSelect::None)
                cost += 2;
            else if (rewrite.select == LocalSelect::AndNot || rewrite.select == LocalSelect::OrNot)
                cost += 2;
            else if (rewrite.select != LocalSelect::Condition)
                ++cost;
            break;
        case op::div: case op::mod:
            cost += 2;
            break;
        case op::shl: case op::lShr: case op::aShr: case op::sliceDynamic:
            cost += 2;
            break;
        case op::concat: case op::arrayCreate:
            cost += 2 * graph_.opOperands(operation).size();
            break;
        default:
            break;
        }
    }
    // Compare, publish, and notify at each compute boundary.
    for (const auto value : results)
        if (published(value))
            cost += 3;
    const auto addLoad = [&](ValueId operand) {
        if (persistentOperand(operand))
            ++cost;
    };
    if (baseline) {
        for (const auto operand : graph_.opOperands(operation))
            addLoad(operand);
    } else {
        operands(operation, rewrite, addLoad);
    }
    return cost;
}

void NodePlanner::estimate()
{
    std::size_t before = 0;
    std::size_t after = 0;
    for (std::size_t i = 0; i < node_.members.size(); ++i) {
        const auto operation = node_.members[i];
        const auto& rewrite = plan_.members[i];
        before += operationCost(operation, {}, true);
        if (!rewrite.omit) {
            after += operationCost(operation, rewrite, false);
            const auto results = graph_.opResults(operation);
            if (rewrite.expressionWidth >= 0 && results.size() == 1 && graph_.valueWidth(results.front()) < 64)
                ++stats_.maskElisions;
        }
    }
    const auto saved = operandLoadsSaved_ + stats_.conditionElisions;
    after -= std::min(after, saved);
    plan_.estimatedBefore = stats_.estimatedBefore = before;
    plan_.estimatedAfter = stats_.estimatedAfter = after;
}

std::pair<LocalNode, LocalStats> NodePlanner::run()
{
    stats_.members = node_.members.size();
    plan_.members.resize(stats_.members);
    // Isolate the local environment from calls, writes, and fixed-point execution.
    if (node_.kind == stage2::NodeKind::Combinational &&
        (options_.widths || options_.cse || options_.dead || options_.selects || options_.loads) &&
        std::ranges::all_of(node_.members, [&](OperationId operation) { return removable(operation); })) {
        facts_.reserve(stats_.members);
        if (options_.cse || options_.loads)
            expressions_.reserve(stats_.members);
        for (std::size_t i = 0; i < node_.members.size(); ++i)
            planMember(i);
        if (options_.dead)
            dropDead();
        if (options_.loads || options_.selects)
            planCaches();
    }
    estimate();
    return {std::move(plan_), stats_};
}

ValueSet boundaryValues(const stage2::Schedule& schedule)
{
    ValueSet boundaries;
    boundaries.reserve(schedule.boundaries.size());
    for (const auto& boundary : schedule.boundaries)
        boundaries.emplace(boundary.value);
    return boundaries;
}

} // namespace

LocalStats& LocalStats::operator+=(const LocalStats& rhs)
{
    members += rhs.members;
    maskElisions += rhs.maskElisions;
    cse += rhs.cse;
    copy += rhs.copy;
    dead += rhs.dead;
    loadElisions += rhs.loadElisions;
    conditionElisions += rhs.conditionElisions;
    selectLogic += rhs.selectLogic;
    selectChains += rhs.selectChains;
    estimatedBefore += rhs.estimatedBefore;
    estimatedAfter += rhs.estimatedAfter;
    return *this;
}

LocalPlan buildLocalPlan(const Graph& graph, const stage2::Schedule& schedule,
                         const LocalOptions& options, std::size_t threads)
{
    const auto boundaries = boundaryValues(schedule);
    const ValueSet visible(schedule.cones.visible.begin(), schedule.cones.visible.end());
    LocalPlan plan;
    plan.options = options;
    plan.nodes.resize(schedule.nodes.size());
    std::vector<LocalStats> stats(schedule.nodes.size());
    stage1::parallelFor(schedule.nodes.size(), threads, [&](std::size_t i) {
        auto result = NodePlanner(graph, schedule.nodes[i], boundaries, visible, options).run();
        plan.nodes[i] = std::move(result.first);
        stats[i] = result.second;
    });
    for (const auto& node : stats)
        plan.stats += node;
    return plan;
}

std::vector<std::string> verifyLocalPlan(const Graph& graph, const stage2::Schedule& schedule,
                                        const LocalPlan& plan, std::size_t threads)
{
    if (plan.nodes.size() != schedule.nodes.size())
        return {"Stage-three local plan has the wrong node count"};
    const auto boundaries = boundaryValues(schedule);
    const ValueSet visible(schedule.cones.visible.begin(), schedule.cones.visible.end());
    std::vector<LocalStats> stats(schedule.nodes.size());
    std::vector<std::uint8_t> changed(schedule.nodes.size());
    stage1::parallelFor(schedule.nodes.size(), threads, [&](std::size_t i) {
        // Re-derive each bounded expression, dominating substitute, and cache from
        // the frozen schedule. Comparing one node at a time bounds scratch space.
        const auto expected = NodePlanner(graph, schedule.nodes[i], boundaries, visible, plan.options).run();
        changed[i] = plan.nodes[i] != expected.first;
        stats[i] = expected.second;
    });
    std::vector<std::string> errors;
    LocalStats total;
    for (std::size_t i = 0; i < stats.size(); ++i) {
        if (changed[i])
            errors.push_back("Invalid stage-three local rewrite in node " + std::to_string(i));
        total += stats[i];
    }
    if (total != plan.stats)
        errors.emplace_back("Stage-three local rewrite count does not match its node plans");
    return errors;
}

} // namespace wolvrix::lib::transform::stage3
