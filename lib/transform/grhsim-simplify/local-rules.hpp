#ifndef WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_LOCAL_RULES_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_LOCAL_RULES_HPP

#include "dialect/grh/ops.hpp"
#include "transform/grhsim-partition/local.hpp"

#include "local-bits.hpp"

namespace wolvrix::lib::transform::simplify {

using LocalValueSet = std::unordered_set<core::ValueId, core::ValueIdHash>;

inline bool scalarLogic(const core::Graph& graph, core::ValueId value)
{
    return graph.valueType(value) == core::ValueType::Logic &&
           graph.valueDomain(value) == core::LogicDomain::TwoState && graph.valueShape(value).empty();
}

inline bool nativeScalar(const core::Graph& graph, core::ValueId value)
{
    return scalarLogic(graph, value) && graph.valueWidth(value) <= 64;
}

std::optional<slang::SVInt> logicConstant(const core::Graph& graph, core::ValueId value);
bool constantZero(const core::Graph& graph, core::ValueId value);
std::optional<bool> unsignedZeroComparison(const core::Graph& graph, core::OperationId operation);
bool constantEnable(const core::Graph& graph, core::ValueId value);
bool removableLocally(const core::Graph& graph, core::OperationId operation);
void canonicalizeTrace(const core::Graph& graph, std::span<const core::ValueId> order,
                       std::vector<core::ValueId>& aliases);

inline void saveLocalExpression(partition::LocalNode& plan, partition::LocalMember& rewrite,
                                partition::LocalExpression expression)
{
    rewrite.expression = static_cast<std::int32_t>(plan.expressions.size());
    plan.expressions.push_back(std::move(expression));
}

template <typename Use>
void localOperands(const core::Graph& graph, const partition::LocalNode& plan,
                   core::OperationId operation, const partition::LocalMember& rewrite, Use&& use)
{
    if (rewrite.replacement.valid()) {
        use(plan.canonical(rewrite.replacement));
        return;
    }
    if (const auto* expression = plan.expression(rewrite)) {
        if (expression->kind == dialect::grh::op::mux && expression->readLow != 0) {
            if (expression->condition)
                use(expression->condition);
            if (expression->readLow != 3 && expression->priorityFallback)
                use(expression->priorityFallback);
            for (const auto& part : expression->parts)
                if (part.low == 0)
                    use(part.value);
            return;
        }
        if (expression->condition)
            use(expression->condition);
        if (expression->array)
            use(expression->array);
        if (expression->priorityFallback)
            use(expression->priorityFallback);
        for (const auto& part : expression->parts)
            use(part.value);
        return;
    }
    const auto args = graph.opOperands(operation);
    if (graph.opKind(operation) != dialect::grh::op::mux || args.size() != 3) {
        for (const auto arg : args)
            use(plan.canonical(arg));
        return;
    }
    use(plan.canonical(args.front()));
    if (rewrite.select == partition::LocalSelect::Condition || rewrite.select == partition::LocalSelect::NotCondition)
        return;
    use(plan.canonical(rewrite.selectTrue.valid() ? rewrite.selectTrue : args[1]));
    if (rewrite.select == partition::LocalSelect::None)
        use(plan.canonical(rewrite.selectFalse.valid() ? rewrite.selectFalse : args[2]));
}

// Per-node scratch shared with the partition step at the points where it plans
// state reads. Both kinds of CSE use one ordered operand lookup table.
class LocalRules {
public:
    LocalRules(const core::Graph& graph, const partition::Node& node, const LocalValueSet& boundaries,
               const LocalValueSet& visible, const partition::LocalOptions& options,
               partition::LocalNode& plan, partition::LocalStats& stats, const LocalValueSet* retained = nullptr)
        : graph_(graph), node_(node), boundaries_(boundaries), visible_(visible), options_(options),
          plan_(plan), stats_(stats), retained_(retained)
    {}

    void reserve(std::size_t members);
    void importConstants(std::span<const core::ValueId> args);
    void simplifyMember(std::size_t index, core::OperationId operation, core::OperationKind kind,
                        core::ValueId result, std::span<const core::ValueId> args, bool native);
    void simplifyReadResult(std::size_t index, core::OperationId operation, core::ValueId result,
                            std::span<const core::ValueId> args, bool native);
    void simplifyArrayCreateRead(std::size_t index, std::size_t source, core::ValueId result,
                                 std::span<const core::ValueId> args, core::OperationId create);
    void dropDead();
    void countMaskElisions();

    bool published(core::ValueId value) const;
    std::size_t guardOf(std::size_t member) const;
    bool sameRegion(std::size_t first, std::size_t second) const;
    std::size_t expressionRegion(std::size_t member) const;
    bool availableIn(core::ValueId value, std::size_t member) const;

    void setRegions(std::span<const std::size_t> guards, std::span<const std::size_t> epochs,
                    const std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash>& positions)
    {
        guards_ = guards;
        epochs_ = epochs;
        positions_ = &positions;
    }

    struct Expression {
        core::OperationKind kind;
        std::int32_t width;
        bool isSigned;
        std::uint64_t parameter;
        core::OperationId state;
        std::size_t region = 0;
        std::size_t stateVersion = 0;

        bool operator==(const Expression&) const = default;
    };

    core::ValueId commonValue(core::OperationId operation, core::ValueId result, const Expression& expression);

private:
    struct Fact {
        std::size_t member;
        std::int32_t width;
        std::optional<std::uint64_t> constant;
        std::optional<KnownBits> bits;
    };

    struct AvailableExpression {
        Expression expression;
        core::OperationId operation;
        core::ValueId result;
    };

    void foldPriorityRun(std::size_t index, core::ValueId result);
    void foldAssemblyReduction(std::size_t index, core::ValueId result, const LocalValueSet& used);
    void foldShannonMux(std::size_t index, core::ValueId result, const LocalValueSet& used,
                        std::uint32_t sharedCondCount);
    std::int32_t width(core::ValueId value) const;
    const Fact* fact(core::ValueId value) const;
    std::int32_t expressionWidth(core::OperationId operation, core::ValueId result,
                                 const partition::LocalMember& rewrite,
                                 std::optional<std::uint64_t> constant) const;
    KnownBits bits(core::ValueId value) const;
    std::optional<KnownBits> knownResult(core::OperationId operation, core::ValueId result,
                                         const partition::LocalMember& rewrite) const;
    std::int32_t knownExpressionWidth(core::OperationId operation, core::ValueId result) const;
    core::ValueId knownIdentity(core::OperationId operation, core::ValueId result) const;
    void planWideSlice(std::size_t index, core::OperationId operation, core::ValueId result,
                       partition::LocalMember& rewrite);
    void planSelect(std::size_t index, std::span<const core::ValueId> args, core::ValueId result,
                    partition::LocalMember& rewrite);
    void simplifyExpression(std::size_t index, core::OperationId operation, core::ValueId result,
                            std::span<const core::ValueId> args, bool native, std::optional<std::uint64_t> constant);

    const core::Graph& graph_;
    const partition::Node& node_;
    const LocalValueSet& boundaries_;
    const LocalValueSet& visible_;
    const partition::LocalOptions& options_;
    partition::LocalNode& plan_;
    partition::LocalStats& stats_;
    const LocalValueSet* retained_;
    std::unordered_map<core::ValueId, Fact, core::ValueIdHash> facts_;
    std::unordered_multimap<std::size_t, AvailableExpression> expressions_;
    std::span<const std::size_t> guards_;
    std::span<const std::size_t> epochs_;
    const std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash>* positions_ = nullptr;
};

} // namespace wolvrix::lib::transform::simplify

#endif
