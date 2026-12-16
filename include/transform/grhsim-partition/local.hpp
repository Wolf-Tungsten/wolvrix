#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_LOCAL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_LOCAL_HPP

#include "transform/grhsim-partition/partition.hpp"

namespace wolvrix::lib::transform::partition {

struct LocalOptions {
    bool widths = true;
    bool cse = true;
    bool dead = true;
    bool selects = true;
    bool loads = true;
    bool knownBits = true;
    bool wideSlices = true;
    bool aggregates = true;
    bool effectNodes = true;
};

// Binary forms use selectTrue as the data operand. AndNot and OrNot negate
// the condition before combining it with the data operand.
enum class LocalSelect : std::uint8_t {
    None, And, Or, AndNot, OrNot, Condition, NotCondition,
    MaskTrue, MaskFalse, OnesTrue, OnesFalse
};

struct LocalProjection {
    core::ValueId value;
    std::int32_t low = 0;
    std::int32_t width = 0;

    bool operator==(const LocalProjection&) const = default;
};

struct LocalExpression {
    core::OperationKind kind;
    // Constant rewrites store an explicitly sized unsigned GRH literal.
    std::string literal;
    core::ValueId condition;
    // A mux with no projected parts selects these literals by condition.
    std::array<std::uint64_t, 2> selectConstants{};
    std::vector<LocalProjection> parts;
    core::OperationId state;
    core::OperationId rowRead;
    core::ValueId array;
    core::ValueId priorityFallback;
    std::int64_t readLow = 0;

    bool operator==(const LocalExpression&) const = default;
};

struct LocalMember {
    core::ValueId replacement;
    core::ValueId selectTrue;
    core::ValueId selectFalse;
    // Bound on the unnormalized emitted expression, or -1 if unknown.
    std::int32_t expressionWidth = -1;
    std::int32_t expression = -1;
    LocalSelect select = LocalSelect::None;
    bool omit = false;
    bool directArrayWrite = false;

    bool operator==(const LocalMember&) const = default;
};

struct LocalCache {
    core::ValueId value;
    std::size_t member = 0;
    std::size_t guard = noNode;
    std::vector<core::OperationId> consumers;

    bool operator==(const LocalCache&) const = default;
};

using LocalValues = std::unordered_set<core::ValueId, core::ValueIdHash>;

struct WriteGroupRun {
    std::size_t begin;
    std::size_t end;
    int64_t id;
    core::ValueId enable;
    std::vector<std::size_t> producers;

    bool operator==(const WriteGroupRun&) const = default;
};

struct SharedWriteCone {
    std::size_t firstTarget;
    std::vector<core::ValueId> enables;
    std::vector<std::size_t> targets;
    std::vector<std::size_t> producers;

    bool operator==(const SharedWriteCone&) const = default;
};

struct GuardedWrites {
    std::unordered_map<core::OperationId, std::vector<std::size_t>, core::OperationIdHash> producers;
    std::vector<WriteGroupRun> runs;
    LocalValues deferred;
    std::vector<SharedWriteCone> shared;
    LocalValues sharedValues; // Moved assignments, with declarations in the enclosing scope.

    // A moved entry-state read can depend on deferring a whole write span.
    std::size_t requiredMergeSpan = 0;

    bool operator==(const GuardedWrites&) const = default;
};

struct LocalNode {
    std::vector<LocalMember> members;
    std::vector<LocalExpression> expressions;
    std::unordered_map<core::ValueId, core::ValueId, core::ValueIdHash> aliases;
    std::unordered_map<core::OperationId, std::vector<core::OperationId>,
                       core::OperationIdHash> provenanceAliases;
    std::vector<LocalCache> loads;
    std::vector<LocalCache> conditions;
    std::shared_ptr<const GuardedWrites> guards;

    core::ValueId canonical(core::ValueId value) const {
        const auto found = aliases.find(value);
        return found != aliases.end() ? found->second : value;
    }

    const LocalExpression* expression(const LocalMember& member) const {
        return member.expression >= 0 ? &expressions.at(member.expression) : nullptr;
    }

    bool operator==(const LocalNode& rhs) const {
        return members == rhs.members && expressions == rhs.expressions && aliases == rhs.aliases &&
               loads == rhs.loads && conditions == rhs.conditions &&
               ((!guards && !rhs.guards) || (guards && rhs.guards && *guards == *rhs.guards));
    }
};

struct LocalStats {
    std::size_t members = 0;
    std::size_t maskElisions = 0;
    std::size_t cse = 0;
    std::size_t copy = 0;
    std::size_t dead = 0;
    std::size_t loadElisions = 0;
    std::size_t conditionElisions = 0;
    std::size_t selectLogic = 0;
    std::size_t selectChains = 0;
    std::size_t knownConstants = 0;
    std::size_t knownMasks = 0;
    std::size_t knownIdentities = 0;
    std::size_t knownSelects = 0;
    std::size_t wideSlices = 0;
    std::size_t aggregateReads = 0;
    std::size_t rowReadsElided = 0;
    std::size_t projectedReads = 0;
    std::size_t aggregateWrites = 0;

    LocalStats& operator+=(const LocalStats& rhs);
    bool operator==(const LocalStats&) const = default;
};

struct LocalPlan {
    LocalOptions options;
    std::vector<LocalNode> nodes;
    LocalStats stats;
    std::array<LocalStats, 3> byKind;
    std::array<LocalStats, 2> byEvent;
};

LocalPlan buildLocalPlan(const core::Graph& graph, const Schedule& schedule,
                         const LocalOptions& options, std::size_t threads);

} // namespace wolvrix::lib::transform::partition

#endif
