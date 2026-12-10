#include "event-semantic-nodes.hpp"

#include "core/op_definition.hpp"
#include "dialect/grh/system_function.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {

using namespace core;

bool isDemanded(const EventAnalysis& analysis, OperationId operation)
{
    const auto* events = analysis.find(operation);
    return events && events->userEvent != emptyEvent;
}

bool isExpression(const Graph& graph, OperationId operation)
{
    const auto effect = operationEffect(graph, operation);
    return (effect == OpEffect::Pure || effect == OpEffect::ReadState) &&
           graph.opKind(operation) != simplify::fixedPoint;
}

using VisibleValues = std::unordered_set<ValueId, ValueIdHash>;

std::uint32_t expressionDestination(const Graph& graph, const EventAnalysis& analysis, OperationId operation,
                                    const VisibleValues& visible, bool outputPhaseLocal,
                                    std::span<const std::uint32_t> owners,
                                    const std::vector<bool>& acceptsExpression)
{
    std::uint32_t destination = kNoCensusNode;
    for (const auto result : graph.opResults(operation)) {
        if (visible.contains(result) ||
            (!outputPhaseLocal && (graph.valueIsOutput(result) || graph.valueIsInout(result))))
            return kNoCensusNode;
        for (const auto& use : graph.valueUsers(result)) {
            if (analysis.outsideUserReasons(use.operation, use.operandIndex))
                return kNoCensusNode;
            if (!analysis.isComputeUse(use.operation, use.operandIndex) || !isDemanded(analysis, use.operation))
                continue;
            const auto reader = owners[use.operation.index];
            if (reader == kNoCensusNode || !acceptsExpression[reader] ||
                (destination != kNoCensusNode && destination != reader))
                return kNoCensusNode;
            destination = reader;
        }
    }
    return destination;
}

} // namespace

EventNodeOwnership formEventNodes(const Graph& graph, Schedule& schedule, const EventAnalysis& analysis,
                                 const EffectAggregation& aggregation, std::span<const OperationId> nba)
{
    EventNodeOwnership ownership;
    ownership.ownerByOp = aggregation.ownerByOp;
    ownership.representatives.reserve(aggregation.nodes.size());
    ownership.decodeFamilyByNode.assign(aggregation.nodes.size(), kNoCensusNode);
    std::vector<bool> acceptsExpression(aggregation.nodes.size());
    for (const auto& effect : aggregation.nodes)
        ownership.representatives.push_back(effect.effects.front());

    const auto appendNode = [&](OperationId root, bool expression, std::uint32_t family = kNoCensusNode) {
        if (ownership.representatives.size() >= kNoCensusNode)
            throw std::length_error("Too many event partition nodes");
        const auto node = static_cast<std::uint32_t>(ownership.representatives.size());
        ownership.representatives.push_back(root);
        ownership.decodeFamilyByNode.push_back(family);
        acceptsExpression.push_back(expression);
        return node;
    };

    schedule.decodeFamilies.clear();
    for (auto& family : readDecodeFamilies(graph)) {
        // A decode bank remains indivisible across its scheduled rows. Rows
        // whose only uses are in another phase or have no demand stay there.
        std::erase_if(family.rows, [&](const DecodeRow& row) { return !isDemanded(analysis, row.operation); });
        if (family.rows.empty())
            continue;
        const auto familyIndex = static_cast<std::uint32_t>(schedule.decodeFamilies.size());
        const auto node = appendNode(family.rows.front().operation, false, familyIndex);
        for (const auto& row : family.rows)
            ownership.ownerByOp[row.operation.index] = node;
        schedule.decodeFamilies.push_back(std::move(family));
    }

    auto visible = simplify::externalPortValues(graph);
    visible.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
    std::vector<bool> peeled(nba.empty() ? 0 : ownership.ownerByOp.size());
    for (const auto operation : nba)
        peeled[operation.index] = true;
    for (auto it = schedule.units.rbegin(); it != schedule.units.rend(); ++it) {
        const auto operation = *it;
        auto& owner = ownership.ownerByOp[operation.index];
        if (owner != kNoCensusNode || !isDemanded(analysis, operation) ||
            (!peeled.empty() && peeled[operation.index]))
            continue;
        const bool expression = isExpression(graph, operation);
        if (expression)
            owner = expressionDestination(graph, analysis, operation, visible, schedule.cones.outputPhaseLocal,
                                          ownership.ownerByOp, acceptsExpression);
        if (owner == kNoCensusNode)
            owner = appendNode(operation, expression);
    }
    return ownership;
}

void writeEventNodeOwnership(std::ostream& output, const Graph& graph, const EventAnalysis& analysis,
                             const EffectAggregation& aggregation, const EventNodeOwnership& ownership,
                             std::span<const DecodeFamily> decodeFamilies, std::span<const OperationId> nba)
{
    struct Description {
        std::uint32_t anchor;
        std::string_view kind;
        std::string rules;
    };
    std::vector<Description> descriptions;
    descriptions.reserve(ownership.representatives.size());
    const auto indivisibleRule = [&](OperationId operation) -> std::string_view {
        const auto kind = graph.opKind(operation);
        if (kind == simplify::fixedPoint)
            return "fixed_point";
        if (kind == dialect::grhsim::op::systemFunction)
            return dialect::grh::systemFunctionEffect(graph, operation);
        return "-";
    };
    for (std::size_t i = 0; i < ownership.representatives.size(); ++i) {
        const auto root = ownership.representatives[i];
        if (i < aggregation.nodes.size()) {
            const auto& effect = aggregation.nodes[i];
            const auto kind = graph.opKind(root);
            if (!isWrite(kind) && !isCall(kind)) {
                descriptions.push_back({root.index, "indivisible", std::string(indivisibleRule(root))});
                continue;
            }
            // Use the smallest input effect ID, independent of writer and box order.
            const auto anchor = std::ranges::min(effect.effects, {}, &OperationId::index).index;
            std::string rules;
            const auto addRule = [&](std::string_view name) {
                if (!rules.empty())
                    rules += ',';
                rules += name;
            };
            if (effect.mergeRules & effectGroupBit(EffectGroup::State))
                addRule("a2_same_state");
            if (effect.mergeRules & effectGroupBit(EffectGroup::Guard))
                addRule("a2_same_guard");
            if (effect.mergeRules & effectGroupBit(EffectGroup::Call))
                addRule("a2_call");
            if (!effect.absorbed.empty())
                addRule("a2_absorb");
            descriptions.push_back({anchor, "effect", std::move(rules)});
        } else if (const auto family = ownership.decodeFamilyByNode[i]; family != kNoCensusNode) {
            const auto row = std::ranges::min_element(decodeFamilies[family].rows, {}, [](const DecodeRow& row) {
                return row.operation.index;
            });
            descriptions.push_back({row->operation.index, "indivisible", "decode_family"});
        } else if (isExpression(graph, root)) {
            descriptions.push_back({root.index, "expression", "a3"});
        } else {
            descriptions.push_back({root.index, "indivisible", std::string(indivisibleRule(root))});
        }
    }

    const std::unordered_set<OperationId, OperationIdHash> peeled(nba.begin(), nba.end());
    output << "op_id\tnode_id\tnode_kind\trules\tmember_role\twrite_state_id\n";
    // GraphStore enumerates live operations in ascending immutable slot order.
    for (const auto operation : graph.operations()) {
        const auto* events = analysis.find(operation);
        if (!events)
            continue;
        const auto node = ownership.ownerByOp[operation.index];
        output << operation.index << '\t';
        if (node == kNoCensusNode) {
            if (peeled.contains(operation)) {
                output << "0\tnba\t-\tnba\t" << stateDeclaration(graph, operation).index << '\n';
            } else if (events->userEvent == emptyEvent) {
                output << "0\tunscheduled\t-\tunscheduled\t0\n";
            } else {
                throw std::logic_error("Missing semantic owner for " + graph.operationDisplayName(operation));
            }
            continue;
        }

        const auto& description = descriptions[node];
        std::string_view role = description.kind;
        std::uint32_t state = 0;
        if (node < aggregation.nodes.size()) {
            const auto kind = graph.opKind(operation);
            if (isWrite(kind)) {
                role = "write";
                state = stateDeclaration(graph, operation).index;
            } else if (isCall(kind)) {
                role = "call";
            } else {
                // R04 counts sample/external nodes as A2 effects.
                role = description.kind == "indivisible" ? "effect" : "a2_absorbed";
            }
        } else if (ownership.decodeFamilyByNode[node] != kNoCensusNode) {
            role = "decode_row";
        }
        const std::string_view rules = description.rules.empty() ? "-" : std::string_view(description.rules);
        output << description.anchor << '\t' << description.kind << '\t' << rules << '\t' << role << '\t' << state << '\n';
    }
}

} // namespace wolvrix::lib::transform::partition
