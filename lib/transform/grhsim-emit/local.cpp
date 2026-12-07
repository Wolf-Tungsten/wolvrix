#include "transform/grhsim-emit/shape.hpp"

#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "local-bits.hpp"

#include <algorithm>
#include <bit>
#include <limits>

namespace wolvrix::lib::transform::emit {
namespace {

using namespace core;
namespace op = dialect::grh::op;

using ValueSet = std::unordered_set<ValueId, ValueIdHash>;
constexpr std::int32_t unknownWidth = std::numeric_limits<std::int32_t>::max();
constexpr std::int32_t maxKnownBits = 4096;

bool scalarLogic(const Graph& graph, ValueId value)
{
    return graph.valueType(value) == ValueType::Logic && graph.valueDomain(value) == LogicDomain::TwoState &&
           graph.valueShape(value).empty();
}

bool nativeScalar(const Graph& graph, ValueId value)
{
    return scalarLogic(graph, value) && graph.valueWidth(value) <= 64;
}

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
    std::optional<KnownBits> bits;
};

struct Expression {
    OperationKind kind;
    std::int32_t width;
    bool isSigned;
    std::uint64_t parameter;
    OperationId state;
    std::size_t region = 0;
    std::size_t stateVersion = 0;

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
    std::vector<OperationId> consumers;
};

struct Uses {
    std::unordered_map<ValueId, std::size_t, ValueIdHash> indexes;
    std::vector<std::pair<ValueId, UseCount>> ordered;

    void add(ValueId value, std::size_t member, OperationId consumer)
    {
        const auto [found, inserted] = indexes.try_emplace(value, ordered.size());
        if (inserted)
            ordered.emplace_back(value, UseCount{member, 1});
        else
            ++ordered[found->second].second.count;
        if (consumer) {
            auto& consumers = ordered[found->second].second.consumers;
            if (consumers.empty() || consumers.back() != consumer) consumers.push_back(consumer);
        }
    }
};

class NodePlanner {
public:
    NodePlanner(const Graph& graph, const partition::Node& node, const ValueSet& boundaries,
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
    KnownBits bits(ValueId value) const;
    std::optional<KnownBits> knownResult(OperationId operation, ValueId result,
                                        const LocalMember& rewrite) const;
    std::int32_t knownExpressionWidth(OperationId operation, ValueId result) const;
    ValueId knownIdentity(OperationId operation, ValueId result) const;
    void saveExpression(LocalMember& rewrite, LocalExpression expression);
    void planWideSlice(std::size_t index, OperationId operation, ValueId result, LocalMember& rewrite);
    void planMember(std::size_t index);
    void planSelect(std::size_t index, std::span<const ValueId> operands, ValueId result, LocalMember& rewrite);
    template <typename Use>
    void operands(OperationId operation, const LocalMember& rewrite, Use&& use) const;
    void dropDead();
    void planCaches();
    void estimate();
    bool published(ValueId value) const;
    bool persistentOperand(ValueId value) const;
    std::size_t operationCost(OperationId operation, const LocalMember& rewrite, bool baseline) const;
    void planRegions();
    void planAggregateRead(std::size_t index);
    void planRowReads();
    void planAggregateWrite(std::size_t index);
    std::size_t guardOf(std::size_t member) const;
    bool sameRegion(std::size_t first, std::size_t second) const;
    std::size_t expressionRegion(std::size_t member) const;
    bool availableIn(ValueId value, std::size_t member) const;

    const Graph& graph_;
    const partition::Node& node_;
    const ValueSet& boundaries_;
    const ValueSet& visible_;
    const LocalOptions& options_;
    LocalNode plan_;
    LocalStats stats_;
    std::size_t operandLoadsSaved_ = 0;
    std::unordered_map<ValueId, Fact, ValueIdHash> facts_;
    std::unordered_multimap<std::size_t, AvailableExpression> expressions_;
    std::vector<std::size_t> guards_;
    std::vector<std::size_t> epochs_;
    std::vector<std::size_t> stateVersions_;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> positions_;
};

void NodePlanner::planRegions()
{
    if (node_.kind == partition::NodeKind::Combinational) {
        if (options_.aggregates) {
            for (std::size_t i = 0; i < node_.members.size(); ++i)
                positions_.emplace(node_.members[i], i);
        }
        return;
    }
    const auto count = node_.members.size();
    guards_.resize(count, partition::noNode);
    epochs_.resize(count);
    stateVersions_.resize(count);
    positions_.reserve(count);
    std::unordered_map<OperationId, std::size_t, OperationIdHash> writes;
    std::size_t epoch = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto operation = node_.members[i];
        positions_.emplace(operation, i);
        epochs_[i] = epoch;
        const auto kind = graph_.opKind(operation);
        if (partition::isRead(kind)) {
            const auto state = partition::stateDeclaration(graph_, operation);
            if (const auto found = writes.find(state); found != writes.end())
                stateVersions_[i] = found->second;
        } else if (!removable(operation)) {
            ++epoch;
            if (partition::isWrite(kind))
                writes[partition::stateDeclaration(graph_, operation)] = i + 1;
        }
    }
    if (node_.kind != partition::NodeKind::Write)
        return;
    auto guards = planGuardedWrites(graph_, node_, visible_);
    for (const auto& run : guards.runs) {
        for (std::size_t i = run.begin; i < run.end; ++i)
            guards_[i] = run.begin;
        for (const auto member : run.producers)
            guards_[member] = run.begin;
    }
    for (const auto& [write, producers] : guards.producers) {
        const auto owner = positions_.at(write);
        guards_[owner] = owner;
        for (const auto member : producers)
            guards_[member] = owner;
    }
    if (!guards.deferred.empty() || !guards.runs.empty())
        plan_.guards = std::make_shared<const GuardedWrites>(std::move(guards));
}

std::size_t NodePlanner::guardOf(std::size_t member) const
{
    return guards_.empty() ? partition::noNode : guards_[member];
}

bool NodePlanner::sameRegion(std::size_t first, std::size_t second) const
{
    return expressionRegion(first) == expressionRegion(second);
}

std::size_t NodePlanner::expressionRegion(std::size_t member) const
{
    const auto guard = guardOf(member);
    if (guard != partition::noNode)
        return node_.members.size() + 1 + guard;
    return epochs_.empty() ? 0 : epochs_[member];
}

bool NodePlanner::availableIn(ValueId value, std::size_t member) const
{
    if (guards_.empty())
        return true;
    const auto producer = positions_.find(graph_.valueDef(plan_.canonical(value)));
    return producer == positions_.end() || guardOf(producer->second) == partition::noNode ||
           guardOf(producer->second) == guardOf(member);
}

void NodePlanner::planAggregateRead(std::size_t index)
{
    const auto operation = node_.members[index];
    auto& rewrite = plan_.members[index];
    if (graph_.opKind(operation) != op::sliceArray || rewrite.omit ||
        rewrite.replacement || rewrite.expression >= 0)
        return;
    const auto result = graph_.opResults(operation).front();
    const auto args = graph_.opOperands(operation);
    if (!scalarLogic(graph_, result) || args.size() < 2)
        return;
    const auto snapshot = args.front();
    const auto type = graph_.valueLogicalType(snapshot);
    if (type.shape.size() != args.size() - 1 || published(snapshot))
        return;
    const auto read = graph_.valueDef(snapshot);
    if (!read)
        return;
    const auto users = graph_.valueUsers(snapshot);
    if (users.size() != 1 || users.front().operation != operation)
        return;
    // The snapshot can be replaced by an element read only before any
    // intervening effect and within the same guard.
    const auto found = positions_.find(read);
    if (found == positions_.end() || found->second >= index || !sameRegion(found->second, index))
        return;
    if (guardOf(index) != partition::noNode && epochs_[found->second] != epochs_[index])
        return;
    if (graph_.opKind(read) == op::registerReadPort) {
        LocalExpression expression{op::sliceArray};
        expression.state = partition::stateDeclaration(graph_, read);
        for (const auto arg : args.subspan(1))
            expression.parts.push_back({plan_.canonical(arg), 0, 0});
        saveExpression(rewrite, std::move(expression));
    } else if (graph_.opKind(read) == op::arrayCreate && args.size() == 2) {
        const auto elements = graph_.opOperands(read);
        const auto* constant = fact(args[1]);
        std::optional<std::uint64_t> selected = constant ? constant->constant : std::nullopt;
        if (!selected && nativeScalar(graph_, args[1])) {
            const auto def = graph_.valueDef(args[1]);
            if (def && graph_.opKind(def) == op::constant)
                selected = constantBits(graph_, def, args[1]);
        }
        if (!selected || *selected >= elements.size())
            return;
        rewrite.replacement = plan_.canonical(elements[*selected]);
        rewrite.expressionWidth = graph_.valueWidth(result);
    } else {
        return;
    }
    plan_.members[found->second].omit = true;
    ++stats_.aggregateReads;
}

void NodePlanner::planAggregateWrite(std::size_t index)
{
    const auto operation = node_.members[index];
    const auto kind = graph_.opKind(operation);
    namespace sim = dialect::grhsim::op;
    if (kind != sim::registerWriteArrayPort && kind != sim::registerWriteArrayMaskPort)
        return;
    const auto state = partition::stateDeclaration(graph_, operation);
    const auto type = dialect::grh::stateLogicalType(graph_, state);
    const auto args = graph_.opOperands(operation);
    const std::size_t dataSlot = args.size() - (kind == sim::registerWriteArrayMaskPort ? 2 : 1);
    if (type.shape.size() != dataSlot - 2 || !scalarLogic(graph_, args[dataSlot]) ||
        graph_.valueWidth(args[dataSlot]) != type.leafWidth())
        return;
    if (kind == sim::registerWriteArrayMaskPort && !scalarLogic(graph_, args.back()))
        return;
    plan_.members[index].directArrayWrite = true;
    ++stats_.aggregateWrites;
}

void NodePlanner::planRowReads()
{
    // Preserve the row's snapshot whenever it is published or consumed across
    // a guard or effect. Within one region each projection can load its lanes
    // at the use site and the intermediate row can be dropped.
    for (std::size_t index = 0; index < node_.members.size(); ++index) {
        const auto read = node_.members[index];
        auto& sourcePlan = plan_.members[index];
        const auto kind = graph_.opKind(read);
        if ((kind != op::sliceArray && !partition::isRead(kind)) || sourcePlan.omit ||
            sourcePlan.replacement || sourcePlan.expression >= 0)
            continue;
        const auto result = graph_.opResults(read).front();
        const auto type = graph_.valueLogicalType(result);
        if (type.kind != ValueType::Logic || (type.shape.empty() && type.width <= 64) || published(result))
            continue;
        const auto users = graph_.valueUsers(result);
        if (users.empty())
            continue;
        std::vector<std::pair<std::size_t, LocalExpression>> projections;
        const auto readOperands = graph_.opOperands(read);
        const bool stateRead = partition::isRead(kind);
        const auto rowIndices = stateRead ? readOperands : readOperands.subspan(1);
        const auto array = stateRead ? ValueId{} : plan_.canonical(readOperands.front());
        const auto state = stateRead ? partition::stateDeclaration(graph_, read) : OperationId{};
        // A packed partial state read can span several physical lanes even though
        // its result type is scalar. Budget projections using the source lanes.
        const auto leaf = kind == op::registerReadArrayPort && type.shape.empty()
            ? dialect::grh::stateLogicalType(graph_, state).leafWidth() : type.leafWidth();
        for (const auto& user : users) {
            const auto found = positions_.find(user.operation);
            if (found == positions_.end() || found->second <= index || user.operandIndex != 0 ||
                !sameRegion(index, found->second) ||
                (!epochs_.empty() && epochs_[index] != epochs_[found->second]))
                break;
            const auto useIndex = found->second;
            const auto& usePlan = plan_.members[useIndex];
            if (usePlan.omit || usePlan.replacement || usePlan.expression >= 0)
                break;
            const auto useKind = graph_.opKind(user.operation);
            if (useKind != op::sliceArray && useKind != op::sliceStatic && useKind != op::assign)
                break;
            const auto useResult = graph_.opResults(user.operation).front();
            if (!scalarLogic(graph_, useResult))
                break;
            const auto useWidth = graph_.valueWidth(useResult);
            int64_t low = 0;
            if (useKind == op::sliceStatic) {
                low = readAttribute<int64_t>(graph_, user.operation, "sliceStart").value();
                if (low < 0 || low >= type.width || useWidth > type.width - low)
                    break;
            }
            if (useKind == op::assign && (type.shape.empty() || useWidth != type.width))
                break;
            if (useKind != op::sliceArray &&
                (leaf > nativeWidthLimit || useWidth > nativeWidthLimit ||
                 (low % leaf + useWidth + leaf - 1) / leaf > inlineReadLanes))
                break;
            LocalExpression expression{useKind};
            expression.state = state;
            expression.rowRead = read;
            expression.array = array;
            expression.readLow = low;
            for (const auto arg : rowIndices)
                expression.parts.push_back({plan_.canonical(arg), 0, 0});
            if (useKind == op::sliceArray) {
                const auto elementIndices = graph_.opOperands(user.operation).subspan(1);
                for (const auto arg : elementIndices)
                    expression.parts.push_back({plan_.canonical(arg), 0, 0});
            }
            projections.emplace_back(useIndex, std::move(expression));
        }
        if (projections.size() != users.size())
            continue;
        for (auto& [useIndex, expression] : projections)
            saveExpression(plan_.members[useIndex], std::move(expression));
        sourcePlan.omit = true;
        ++stats_.rowReadsElided;
        stats_.projectedReads += projections.size();
    }
}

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
    return kind != simplify::fixedPoint && (partition::isRead(kind) || operationEffect(graph_, operation) == OpEffect::Pure);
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

void NodePlanner::planSelect(std::size_t index, std::span<const ValueId> args, ValueId result,
                             LocalMember& rewrite)
{
    const auto condition = plan_.canonical(args[0]);
    const auto simplify = [&](ValueId branch, bool onTrue) {
        const auto* known = fact(branch);
        if (!known || !sameRegion(index, known->member))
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

KnownBits NodePlanner::bits(ValueId value) const
{
    if (const auto* known = fact(value); known && known->bits)
        return *known->bits;
    return KnownBits(graph_.valueWidth(value));
}

std::optional<KnownBits> NodePlanner::knownResult(OperationId operation, ValueId result,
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

std::int32_t NodePlanner::knownExpressionWidth(OperationId operation, ValueId result) const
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

ValueId NodePlanner::knownIdentity(OperationId operation, ValueId result) const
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

void NodePlanner::saveExpression(LocalMember& rewrite, LocalExpression expression)
{
    rewrite.expression = static_cast<std::int32_t>(plan_.expressions.size());
    plan_.expressions.push_back(std::move(expression));
}

void NodePlanner::planWideSlice(std::size_t index, OperationId operation, ValueId result, LocalMember& rewrite)
{
    if (graph_.opKind(operation) != op::sliceStatic)
        return;
    const auto value = graph_.opOperands(operation).front();
    if (!scalarLogic(graph_, value) || graph_.valueWidth(value) <= 64 || published(value))
        return;
    const auto* source = fact(value);
    if (!source || !sameRegion(source->member, index))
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
    saveExpression(rewrite, std::move(expression));
    plan_.members[source->member].omit = true;
    ++stats_.wideSlices;
}

void NodePlanner::planMember(std::size_t index)
{
    const auto operation = node_.members[index];
    if (!removable(operation))
        return;
    const auto kind = graph_.opKind(operation);
    const auto args = graph_.opOperands(operation);
    const auto results = graph_.opResults(operation);
    if (results.size() != 1 || !scalarLogic(graph_, results.front()))
        return;
    const auto result = results.front();
    auto& rewrite = plan_.members[index];
    const bool native = nativeScalar(graph_, result);
    if (!native && !options_.knownBits && !options_.wideSlices)
        return;
    const auto constant = native && kind == op::constant
        ? constantBits(graph_, operation, result) : std::nullopt;

    const bool stateRead = partition::isRead(kind);
    if (native && (stateRead ? options_.loads : options_.cse && commonExpression(kind))) {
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
            else if (stateRead) {
                expression.state = partition::stateDeclaration(graph_, operation);
                expression.stateVersion = stateVersions_.empty() ? 0 : stateVersions_[index];
            }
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
            saveExpression(rewrite, std::move(expression));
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
        bound = static_cast<int32_t>(known->one.getActiveBits());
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

template <typename Use>
void NodePlanner::operands(OperationId operation, const LocalMember& rewrite, Use&& use) const
{
    if (rewrite.replacement.valid()) {
        use(plan_.canonical(rewrite.replacement));
        return;
    }
    if (const auto* expression = plan_.expression(rewrite)) {
        if (expression->condition)
            use(expression->condition);
        if (expression->array)
            use(expression->array);
        for (const auto& part : expression->parts)
            use(part.value);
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
    const bool provenance = core::detail::firrtlProvenanceEnabled();
    std::unordered_map<std::size_t, Uses> conditionUses;
    for (std::size_t i = 0; i < node_.members.size(); ++i) {
        const auto operation = node_.members[i];
        const auto& rewrite = plan_.members[i];
        if (rewrite.omit || rewrite.replacement.valid() || rewrite.expression >= 0 || graph_.opKind(operation) != op::mux)
            continue;
        const auto condition = plan_.canonical(graph_.opOperands(operation).front());
        if (nativeScalar(graph_, condition) && availableIn(condition, i))
            conditionUses[guardOf(i)].add(condition, i, provenance ? operation : OperationId{});
    }
    if (options_.selects) {
        for (const auto& [guard, uses] : conditionUses) {
            for (const auto& [value, use] : uses.ordered) {
                if (use.count > 1) {
                    plan_.conditions.push_back({value, use.first, guard, use.consumers});
                    stats_.conditionElisions += use.count - 1;
                }
            }
        }
    }
    std::unordered_map<std::size_t, Uses> loadUses;
    for (std::size_t i = 0; options_.loads && i < node_.members.size(); ++i) {
        const auto operation = node_.members[i];
        const auto& rewrite = plan_.members[i];
        if (rewrite.omit || !removable(operation))
            continue;
        const auto guard = guardOf(i);
        const auto condition = options_.selects && !rewrite.replacement.valid() && rewrite.expression < 0 &&
            graph_.opKind(operation) == op::mux
            ? plan_.canonical(graph_.opOperands(operation).front()) : ValueId{};
        bool firstOperand = true;
        operands(operation, rewrite, [&](ValueId operand) {
            if (std::exchange(firstOperand, false) && condition == operand) {
                const auto cache = conditionUses.find(guard);
                if (cache != conditionUses.end()) {
                    const auto found = cache->second.indexes.find(condition);
                    if (found != cache->second.indexes.end() &&
                        cache->second.ordered[found->second].second.first < i) {
                        if (persistentOperand(operand))
                            ++operandLoadsSaved_;
                        return;
                    }
                }
            }
            if (persistentOperand(operand))
                loadUses[guard].add(operand, i, provenance ? operation : OperationId{});
        });
    }
    for (const auto& [guard, uses] : loadUses) {
        for (const auto& [value, use] : uses.ordered) {
            if (use.count > 1) {
                plan_.loads.push_back({value, use.first, guard, use.consumers});
                stats_.loadElisions += use.count - 1;
                operandLoadsSaved_ += use.count - 1;
            }
        }
    }
    std::ranges::stable_sort(plan_.loads, {}, &LocalCache::member);
    std::ranges::sort(plan_.conditions, {}, &LocalCache::member);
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
    if (const auto* expression = baseline ? nullptr : plan_.expression(rewrite)) {
        if (expression->kind == op::mux)
            cost += 2;
        for (const auto& part : expression->parts)
            cost += part.low != 0;
    } else if (baseline || !rewrite.replacement.valid()) {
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
        case op::sliceStatic:
            cost += readAttribute<int64_t>(graph_, operation, "sliceStart").value() != 0;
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
    const bool combinational = node_.kind == partition::NodeKind::Combinational;
    if ((combinational || options_.effectNodes) &&
        (options_.widths || options_.cse || options_.dead || options_.selects || options_.loads ||
         options_.knownBits || options_.wideSlices || options_.aggregates) &&
        std::ranges::none_of(node_.members, [&](OperationId operation) {
            return graph_.opKind(operation) == simplify::fixedPoint ||
                   (combinational && !removable(operation));
        })) {
        planRegions();
        facts_.reserve(stats_.members);
        if (options_.cse || options_.loads)
            expressions_.reserve(stats_.members);
        for (std::size_t i = 0; i < node_.members.size(); ++i) {
            planMember(i);
            if (options_.aggregates) {
                planAggregateRead(i);
                planAggregateWrite(i);
            }
        }
        if (options_.aggregates)
            planRowReads();
        if (options_.dead)
            dropDead();
        if (options_.loads || options_.selects)
            planCaches();
    }
    estimate();
    return {std::move(plan_), stats_};
}

ValueSet boundaryValues(const partition::Schedule& schedule)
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
    knownConstants += rhs.knownConstants;
    knownMasks += rhs.knownMasks;
    knownIdentities += rhs.knownIdentities;
    knownSelects += rhs.knownSelects;
    wideSlices += rhs.wideSlices;
    aggregateReads += rhs.aggregateReads;
    rowReadsElided += rhs.rowReadsElided;
    projectedReads += rhs.projectedReads;
    aggregateWrites += rhs.aggregateWrites;
    estimatedBefore += rhs.estimatedBefore;
    estimatedAfter += rhs.estimatedAfter;
    return *this;
}

LocalPlan buildLocalPlan(const Graph& graph, const partition::Schedule& schedule,
                         const LocalOptions& options, std::size_t threads)
{
    const auto boundaries = boundaryValues(schedule);
    auto visible = boundaries;
    visible.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
    LocalPlan plan;
    plan.options = options;
    plan.nodes.resize(schedule.nodes.size());
    std::vector<LocalStats> stats(schedule.nodes.size());
    simplify::parallelFor(schedule.nodes.size(), threads, [&](std::size_t i) {
        auto result = NodePlanner(graph, schedule.nodes[i], boundaries, visible, options).run();
        plan.nodes[i] = std::move(result.first);
        stats[i] = result.second;
    });
    for (std::size_t i = 0; i < stats.size(); ++i) {
        plan.stats += stats[i];
        plan.byKind[static_cast<std::size_t>(schedule.nodes[i].kind)] += stats[i];
    }
    return plan;
}

std::vector<std::string> verifyLocalPlan(const Graph& graph, const partition::Schedule& schedule,
                                        const LocalPlan& plan, std::size_t threads)
{
    if (plan.nodes.size() != schedule.nodes.size())
        return {"Stage-three local plan has the wrong node count"};
    const auto boundaries = boundaryValues(schedule);
    auto visible = boundaries;
    visible.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
    std::vector<LocalStats> stats(schedule.nodes.size());
    std::vector<std::uint8_t> changed(schedule.nodes.size());
    simplify::parallelFor(schedule.nodes.size(), threads, [&](std::size_t i) {
        // Re-derive each bounded expression, dominating substitute, and cache from
        // the frozen schedule. Comparing one node at a time bounds scratch space.
        const auto expected = NodePlanner(graph, schedule.nodes[i], boundaries, visible, plan.options).run();
        changed[i] = plan.nodes[i] != expected.first;
        stats[i] = expected.second;
    });
    std::vector<std::string> errors;
    LocalStats total;
    std::array<LocalStats, 3> byKind{};
    for (std::size_t i = 0; i < stats.size(); ++i) {
        if (changed[i])
            errors.push_back("Invalid stage-three local rewrite in node " + std::to_string(i));
        total += stats[i];
        byKind[static_cast<std::size_t>(schedule.nodes[i].kind)] += stats[i];
    }
    if (total != plan.stats || byKind != plan.byKind)
        errors.emplace_back("Stage-three local rewrite count does not match its node plans");
    return errors;
}

} // namespace wolvrix::lib::transform::emit
