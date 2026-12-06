#ifndef WOLVRIX_TRANSFORM_GRHSIM_STAGE3_LOCAL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_STAGE3_LOCAL_HPP

#include "transform/grhsim-stage2/stage2.hpp"

namespace wolvrix::lib::transform::stage3 {

struct LocalOptions {
    bool widths = true;
    bool cse = true;
    bool dead = true;
    bool selects = true;
    bool loads = true;
};

// Binary forms use selectTrue as the data operand. AndNot and OrNot negate
// the condition before combining it with the data operand.
enum class LocalSelect : std::uint8_t { None, And, Or, AndNot, OrNot, Condition, NotCondition };

struct LocalMember {
    core::ValueId replacement;
    core::ValueId selectTrue;
    core::ValueId selectFalse;
    // Bound on the unnormalized emitted expression, or -1 if unknown.
    std::int32_t expressionWidth = -1;
    LocalSelect select = LocalSelect::None;
    bool omit = false;

    bool operator==(const LocalMember&) const = default;
};

struct LocalCache {
    core::ValueId value;
    std::size_t member = 0;

    bool operator==(const LocalCache&) const = default;
};

struct LocalNode {
    std::vector<LocalMember> members;
    std::unordered_map<core::ValueId, core::ValueId, core::ValueIdHash> aliases;
    std::vector<LocalCache> loads;
    std::vector<LocalCache> conditions;
    std::size_t estimatedBefore = 0;
    std::size_t estimatedAfter = 0;

    core::ValueId canonical(core::ValueId value) const {
        const auto found = aliases.find(value);
        return found != aliases.end() ? found->second : value;
    }

    bool operator==(const LocalNode&) const = default;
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
    std::size_t estimatedBefore = 0;
    std::size_t estimatedAfter = 0;

    LocalStats& operator+=(const LocalStats& rhs);
    bool operator==(const LocalStats&) const = default;
};

struct LocalPlan {
    LocalOptions options;
    std::vector<LocalNode> nodes;
    LocalStats stats;
};

LocalPlan buildLocalPlan(const core::Graph& graph, const stage2::Schedule& schedule,
                         const LocalOptions& options, std::size_t threads);
std::vector<std::string> verifyLocalPlan(const core::Graph& graph, const stage2::Schedule& schedule,
                                        const LocalPlan& plan, std::size_t threads);

} // namespace wolvrix::lib::transform::stage3

#endif
