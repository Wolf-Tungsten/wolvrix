#include "event-semantic-nodes.hpp"

#include "core/op_definition.hpp"

#include <algorithm>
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

using VisibleValues = std::unordered_set<ValueId, ValueIdHash>;

std::uint32_t expressionDestination(const Graph& graph, const EventAnalysis& analysis, OperationId operation,
                                    const VisibleValues& visible, std::span<const std::uint32_t> owners,
                                    const std::vector<bool>& acceptsExpression)
{
    std::uint32_t destination = kNoCensusNode;
    for (const auto result : graph.opResults(operation)) {
        if (visible.contains(result) || graph.valueIsOutput(result) || graph.valueIsInout(result))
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
        const auto effect = operationEffect(graph, operation);
        const bool expression = (effect == OpEffect::Pure || effect == OpEffect::ReadState) &&
                                graph.opKind(operation) != simplify::fixedPoint;
        if (expression)
            owner = expressionDestination(graph, analysis, operation, visible, ownership.ownerByOp, acceptsExpression);
        if (owner == kNoCensusNode)
            owner = appendNode(operation, expression);
    }
    return ownership;
}

} // namespace wolvrix::lib::transform::partition
