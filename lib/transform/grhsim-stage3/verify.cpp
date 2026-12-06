#include "transform/grhsim-stage3/stage3.hpp"

#include "core/attributes.hpp"
#include "transform/grhsim-stage1/stage1.hpp"

namespace wolvrix::lib::transform::stage3 {
namespace {

using namespace core;

void checkStatements(const Graph& graph, std::span<const OperationId> expected,
                     std::span<const Statement> shaped, std::string_view section,
                     std::vector<std::string>& issues)
{
    std::size_t index = 0;
    OperationId previous;
    const auto checkOperation = [&](OperationId operation) {
        if (index >= expected.size() || operation != expected[index]) {
            const auto expectedName = index < expected.size()
                ? graph.operationDisplayName(expected[index]) : std::string("end of section");
            issues.emplace_back(std::string(section) + " expected shape for " + expectedName +
                                ", found operation #" + std::to_string(operation.index));
            return false;
        }
        previous = operation;
        ++index;
        return true;
    };
    for (const auto& statement : shaped) {
        if (statement.code.empty())
            issues.emplace_back(std::string(section) + " contains an empty statement");
        if (statement.operation && previous != statement.operation && !checkOperation(statement.operation)) return;
        for (const auto operation : statement.additionalOperations)
            if (!checkOperation(operation)) return;
    }
    if (index < expected.size())
        issues.emplace_back(std::string(section) + " missing shape for " +
                            graph.operationDisplayName(expected[index]));
}

} // namespace

std::vector<std::string> verifyShape(const Graph& graph, const stage2::Schedule& schedule,
                                    const Shape& shape, std::size_t threads, const LocalPlan* local)
{
    std::vector<std::string> issues;
    if (shape.nodes.size() != schedule.nodes.size() || shape.nodeGates.size() != schedule.nodes.size() ||
        shape.nba.size() != schedule.states.size() || shape.nodeDispatchStatements.size() != schedule.nodes.size() ||
        (local && local->nodes.size() != schedule.nodes.size())) {
        issues.emplace_back("Shape partition, gates or NBA table differ from the stage-two checkpoint");
        return issues;
    }
    if (shape.className.empty() || shape.fileStem.empty())
        issues.emplace_back("Shape lacks model class or file name");
    if (shape.boundaryValues.size() != schedule.boundaries.size())
        issues.emplace_back("Shape boundary count differs from the stage-two checkpoint");
    const auto boundaryCount = std::min(shape.boundaryValues.size(), schedule.boundaries.size());
    const auto nodeCount = schedule.nodes.size();
    const auto stateEnd = nodeCount + schedule.states.size();
    const auto boundaryEnd = stateEnd + boundaryCount;
    std::vector<std::vector<std::string>> sections(boundaryEnd + shape.fixedPoints.size());
    stage1::parallelFor(sections.size(), threads, [&](std::size_t i) {
        if (i < nodeCount) {
            const auto label = "Compute node " + std::to_string(i);
            const auto& gate = shape.nodeGates[i];
            if (gate.empty() || (gate == "true") != schedule.nodes[i].gate.empty())
                sections[i].emplace_back(label + " has an inconsistent event gate");
            const auto& members = schedule.nodes[i].members;
            if (!local || std::ranges::none_of(local->nodes[i].members, &LocalMember::omit)) {
                checkStatements(graph, members, shape.nodes[i], label, sections[i]);
            } else if (local->nodes[i].members.size() != members.size()) {
                sections[i].emplace_back(label + " has an inconsistent local member plan");
            } else {
                std::vector<OperationId> live;
                live.reserve(members.size());
                for (std::size_t member = 0; member < members.size(); ++member)
                    if (!local->nodes[i].members[member].omit)
                        live.push_back(members[member]);
                checkStatements(graph, live, shape.nodes[i], label, sections[i]);
            }
        } else if (i < stateEnd) {
            const auto state = i - nodeCount;
            checkStatements(graph, schedule.states[state].nba, shape.nba[state],
                            "NBA state " + graph.operationDisplayName(schedule.states[state].declaration),
                            sections[i]);
        } else if (i < boundaryEnd) {
            const auto& expected = schedule.boundaries[i - stateEnd];
            const auto actual = shape.boundaryValues[i - stateEnd];
            if (expected.value != actual)
                sections[i].emplace_back("Shape changed boundary for " + graph.valueDisplayName(expected.value));
        } else {
            const auto& unit = shape.fixedPoints[i - boundaryEnd];
            const auto bodyName = readAttribute<std::string>(graph, unit.operation, "bodyGraph");
            const auto* body = bodyName ? graph.owner().findGraph(*bodyName) : nullptr;
            if (unit.name.empty() || unit.diagnostic.empty() || !body)
                sections[i].emplace_back("Incomplete fixed-point shape for " + unit.name);
            else
                checkStatements(*body, body->operations(), unit.body, unit.name, sections[i]);
        }
    });
    for (auto& section : sections)
        issues.insert(issues.end(), std::make_move_iterator(section.begin()), std::make_move_iterator(section.end()));
    checkStatements(graph, schedule.cones.event, shape.event, "Event cone", issues);
    checkStatements(graph, schedule.cones.output, shape.output, "Output cone", issues);
    std::unordered_map<OperationId, std::size_t, OperationIdHash> fixedUses;
    const auto countFixed = [&](std::span<const OperationId> operations) {
        for (const auto op : operations)
            if (graph.opKind(op) == stage1::fixedPoint)
                ++fixedUses[op];
    };
    for (const auto& node : schedule.nodes)
        countFixed(node.members);
    countFixed(schedule.cones.event);
    countFixed(schedule.cones.output);
    std::unordered_set<std::string_view> fixedNames;
    for (const auto& unit : shape.fixedPoints) {
        const auto use = fixedUses.find(unit.operation);
        if (!fixedNames.insert(unit.name).second || use == fixedUses.end() || use->second == 0)
            issues.emplace_back("Unexpected fixed-point instance " + unit.name);
        else
            --use->second;
    }
    for (const auto op : graph.operations())
        if (const auto use = fixedUses.find(op); use != fixedUses.end() && use->second != 0)
            issues.emplace_back("Missing fixed-point shape for " + graph.operationDisplayName(op));
    return issues;
}

} // namespace wolvrix::lib::transform::stage3
