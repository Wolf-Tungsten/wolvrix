#include "transform/grhsim-partition/partition.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <array>
#include <map>
#include <set>
#include <tuple>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

using Issues = std::vector<std::string>;
using OpSet = std::unordered_set<OperationId, OperationIdHash>;
using ValueSet = std::unordered_set<ValueId, ValueIdHash>;

struct OperationLess {
    bool operator()(OperationId left, OperationId right) const
    {
        return std::tie(left.index, left.generation, left.graph.index, left.graph.generation) <
               std::tie(right.index, right.generation, right.graph.index, right.graph.generation);
    }
};

struct GateLess {
    bool operator()(const Gate& left, const Gate& right) const
    {
        return std::ranges::lexicographical_compare(left, right, OperationLess{});
    }
};

struct Location {
    std::size_t occurrences = 0;
    NodeId node = noNode;
    std::size_t member = 0;
    OperationId nbaState;
    Cone cone = Cone::Compute;
};

struct Writer {
    OperationId operation;
    int64_t order;
    Gate gate;
};

struct StateUses {
    std::vector<Writer> writes;
    std::map<NodeId, OperationId> reads;
    std::set<NodeId> writers;
    std::vector<const State*> rows;
};

struct Facts {
    const Graph& graph;
    const Schedule& schedule;
    std::unordered_map<OperationId, Location, OperationIdHash> locations;
    std::vector<std::size_t> positions;
    std::vector<std::size_t> visits;
    std::map<OperationId, StateUses, OperationLess> states;
    ValueSet outputs;
    OpSet phaseMembers;

    Facts(const Graph& graph, const Schedule& schedule)
        : graph(graph), schedule(schedule), positions(schedule.nodes.size(), noNode),
          visits(schedule.nodes.size())
    {
        for (const auto op : graph.operations()) {
            Location location;
            if (const auto cone = schedule.cones.operations.find(op); cone != schedule.cones.operations.end())
                location.cone = cone->second;
            locations.emplace(op, location);
            const auto kind = graph.opKind(op);
            if (kind == grh::op::registerDecl || kind == grh::op::latch)
                states.try_emplace(op);
        }
        for (std::size_t i = 0; i < schedule.compute.size(); ++i) {
            const auto node = schedule.compute[i];
            if (node < visits.size()) {
                ++visits[node];
                positions[node] = i;
            }
        }
        for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
            const auto& members = schedule.nodes[node].members;
            for (std::size_t i = 0; i < members.size(); ++i) {
                if (const auto location = locations.find(members[i]); location != locations.end()) {
                    ++location->second.occurrences;
                    location->second.node = node;
                    location->second.member = i;
                }
            }
        }
        for (const auto& state : schedule.states) {
            states[state.declaration].rows.push_back(&state);
            for (const auto op : state.nba) {
                if (const auto location = locations.find(op); location != locations.end()) {
                    ++location->second.occurrences;
                    location->second.nbaState = state.declaration;
                }
            }
        }
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            const auto& location = at(op);
            if (isRead(kind) && location.node != noNode)
                states[stateDeclaration(graph, op)].reads.try_emplace(location.node, op);
            if (isWrite(kind)) {
                auto& uses = states[stateDeclaration(graph, op)];
                uses.writes.push_back({op, readAttribute<int64_t>(graph, op, "writerOrder").value_or(-1),
                                       eventGate(graph, op)});
                if (location.node != noNode) uses.writers.insert(location.node);
            }
        }
        for (auto& [state, uses] : states)
            std::ranges::sort(uses.writes, {}, &Writer::order);
        for (const auto& port : graph.outputPorts()) outputs.insert(port.value);
        for (const auto& port : graph.inoutPorts()) {
            outputs.insert(port.out);
            outputs.insert(port.oe);
        }
        phaseMembers.insert(schedule.cones.event.begin(), schedule.cones.event.end());
        phaseMembers.insert(schedule.cones.output.begin(), schedule.cones.output.end());
    }

    const Location& at(OperationId op) const { return locations.at(op); }

    std::string describe(OperationId op, NodeId node = noNode) const
    {
        const auto location = locations.find(op);
        if (node == noNode && location != locations.end()) node = location->second.node;
        const auto site = node != noNode ? "node " + std::to_string(node) :
                          location != locations.end() && location->second.nbaState ? "NBA" : "outside Compute nodes";
        return site + " operation " + (location != locations.end() ? graph.operationDisplayName(op)
                                                                        : "#" + std::to_string(op.index));
    }

    bool precedes(OperationId before, OperationId after) const
    {
        const auto& left = at(before);
        const auto& right = at(after);
        return left.node != noNode && right.node != noNode &&
               std::pair(positions[left.node], left.member) < std::pair(positions[right.node], right.member);
    }

    bool leaves(ValueId value, NodeId node) const
    {
        return outputs.contains(value) || std::ranges::any_of(graph.valueUsers(value), [&](const auto& use) {
            return at(use.operation).node != node ||
                   phaseMembers.contains(use.operation) ||
                   (use.operandIndex >= 2 && isDelayedDisplay(graph, use.operation));
        });
    }
};

void checkSameStateGate(const Facts& facts, Issues& issues)
{
    for (const auto& [state, uses] : facts.states) {
        std::map<Gate, OperationId, GateLess> first;
        for (const auto& write : uses.writes) {
            const auto node = facts.at(write.operation).node;
            if (node == noNode) continue;
            const auto [earlier, fresh] = first.emplace(write.gate, write.operation);
            if (!fresh && facts.at(earlier->second).node != node)
                issues.push_back("clause 1: " + facts.describe(write.operation) + " and " +
                                 facts.describe(earlier->second) + " split writers of " +
                                 facts.graph.operationDisplayName(state) + " with the same event gate");
        }
    }
}

void checkSemanticOwnership(const Facts& facts, Issues& issues)
{
    const auto& schedule = facts.schedule;
    if (schedule.semanticOwners.size() != schedule.units.size()) {
        issues.push_back("Semantic ownership does not cover all partition units");
        return;
    }
    const auto operations = facts.graph.operations();
    const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<uint8_t> seen(static_cast<std::size_t>(maxIndex) + 1);
    std::vector<std::size_t> sizes(schedule.nodes.size());
    for (std::size_t i = 0; i < schedule.units.size(); ++i) {
        const auto op = schedule.units[i];
        const auto location = facts.locations.find(op);
        if (location == facts.locations.end() || location->second.cone != Cone::Compute || seen[op.index]++) {
            issues.push_back("Invalid or repeated semantic unit " + facts.describe(op));
            return;
        }
        const auto root = schedule.semanticOwners[i];
        if (root >= schedule.units.size() || schedule.semanticOwners[root] != root) {
            issues.push_back("Invalid semantic root for " + facts.describe(schedule.units[i]));
            return;
        }
        const auto& here = location->second;
        const auto target = facts.locations.find(schedule.units[root]);
        if (target == facts.locations.end() || here.node != target->second.node ||
            here.nbaState != target->second.nbaState) {
            issues.push_back("Semantic node split across scheduling boundaries at " + facts.describe(schedule.units[i]));
            return;
        }
        if (i == root && here.node != noNode)
            ++sizes[here.node];
    }
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        const auto weight = sizes[node];
        const auto& box = schedule.nodes[node];
        if (box.oversizedSemanticRoots ?
            (weight != box.oversizedSemanticRoots || weight <= schedule.capacityLimit() ||
             box.kind == NodeKind::Call || box.decodeFamily.has_value()) : weight > schedule.capacityLimit()) {
            issues.push_back("Invalid semantic supernode capacity at " + facts.describe(box.members.front(), node));
            return;
        }
    }
    for (const auto& [op, location] : facts.locations) {
        if (location.cone == Cone::Compute && !seen[op.index]) {
            issues.push_back("Missing semantic owner for " + facts.describe(op));
            return;
        }
    }
}

void checkNodeEffects(const Facts& facts, Issues& writeIssues, Issues& gateIssues, Issues& callIssues,
                      Issues& roleIssues, NodeId id)
{
    const auto& graph = facts.graph;
    const auto& node = facts.schedule.nodes[id];
    OperationId firstWriter, firstCall, voidCall, heldCall, firstEvent;
    Gate firstGate;
    bool uniqueGate = true;
    for (const auto op : node.members) {
        if (!facts.locations.contains(op)) continue;
        const auto kind = graph.opKind(op);
        if (isWrite(kind) && !firstWriter) firstWriter = op;
        if (isCall(kind)) {
            if (!firstCall) firstCall = op;
            if (graph.opResults(op).empty()) voidCall = op;
            else heldCall = op;
        }
        if (!isWrite(kind) && !isCall(kind)) continue;
        const auto gate = eventGate(graph, op);
        if (!firstEvent) {
            firstEvent = op;
            firstGate = gate;
        } else if (gate != firstGate) {
            uniqueGate = false;
        }
        if (gate != node.gate || gate != firstGate)
            gateIssues.push_back("clause 3: " + facts.describe(op, id) +
                                 " has an event gate different from its node gate");
    }
    const auto expected = firstWriter ? NodeKind::Write : firstCall ? NodeKind::Call : NodeKind::Combinational;
    if (node.kind != expected || !uniqueGate || node.gate != firstGate)
        roleIssues.push_back("clause 7: " + facts.describe(firstEvent ? firstEvent : node.members.front(), id) +
                             " gives a different node kind or event gate than its members");
    if (firstWriter && heldCall)
        callIssues.push_back("clause 4: " + facts.describe(heldCall, id) + " returns a held result in a node with " +
                             facts.describe(firstWriter, id));

    for (const auto op : node.members) {
        if (!facts.locations.contains(op)) continue;
        const auto kind = graph.opKind(op);
        if ((firstWriter || !firstGate.empty()) && !isWrite(kind) && !isCall(kind)) {
            const auto effect = operationEffect(graph, op);
            if (effect != OpEffect::Pure && effect != OpEffect::ReadState) {
                auto& issues = firstWriter ? writeIssues : gateIssues;
                issues.push_back(std::string(firstWriter ? "clause 2: " : "clause 3: ") + facts.describe(op, id) +
                                 " has an ungated effect inside an event-gated node");
            }
        }
        for (const auto value : graph.opResults(op)) {
            if (!facts.leaves(value, id)) continue;
            if (firstWriter)
                writeIssues.push_back("clause 2: " + facts.describe(op, id) + " exports " + graph.valueDisplayName(value));
            if (voidCall || (heldCall && !isCall(kind)))
                callIssues.push_back("clause 4: " + facts.describe(op, id) + " exports " + graph.valueDisplayName(value) +
                                     " from a node containing " + facts.describe(voidCall ? voidCall : heldCall, id));
        }
    }
}

void checkWriterOrder(const Facts& facts, Issues& issues)
{
    for (const auto& [state, uses] : facts.states) {
        std::set<Gate, GateLess> seen;
        const Writer* previous = nullptr;
        const Writer* repeated = nullptr;
        for (const auto& write : uses.writes) {
            if (!previous || write.gate != previous->gate) {
                if (!seen.insert(write.gate).second) repeated = &write;
            }
            previous = &write;
        }
        if (repeated) {
            if (uses.rows.empty() || uses.rows.front()->nba.empty())
                issues.push_back("clause 5: " + facts.describe(repeated->operation) +
                                 " repeats a nonadjacent gate for state " + facts.graph.operationDisplayName(state) +
                                 " and requires NBA");
            continue;
        }
        previous = nullptr;
        for (const auto& write : uses.writes) {
            if (previous && facts.at(previous->operation).node != noNode && facts.at(write.operation).node != noNode &&
                !facts.precedes(previous->operation, write.operation))
                issues.push_back("clause 5: " + facts.describe(write.operation) + " must follow " +
                                 facts.describe(previous->operation) + " in writerOrder");
            previous = &write;
        }
    }
}

void checkDependencies(const Facts& facts, Issues& issues)
{
    const auto& graph = facts.graph;
    for (const auto consumer : graph.operations()) {
        const auto& consumerLocation = facts.at(consumer);
        if (consumerLocation.node == noNode) continue;
        const auto operands = graph.opOperands(consumer);
        for (std::size_t i = 0; i < operands.size(); ++i) {
            if (i >= 2 && isDelayedDisplay(graph, consumer)) continue;
            const auto producer = graph.valueDef(operands[i]);
            if (!producer) continue;
            const auto& producerLocation = facts.at(producer);
            if (producerLocation.node != noNode && !facts.precedes(producer, consumer))
                issues.push_back("clause 6: " + facts.describe(consumer) + " consumes " + graph.valueDisplayName(operands[i]) +
                                 " before " + facts.describe(producer) + " produces it");
            if (producerLocation.cone == Cone::Output)
                issues.push_back("clause 6: " + facts.describe(consumer) + " consumes Output value " +
                                 graph.valueDisplayName(operands[i]) + " before p_output");
        }
    }
    for (const auto& [state, uses] : facts.states) {
        OperationId firstWrite;
        for (const auto& write : uses.writes) {
            if (facts.at(write.operation).node != noNode &&
                (!firstWrite || facts.precedes(write.operation, firstWrite)))
                firstWrite = write.operation;
        }
        if (!firstWrite) continue;
        for (const auto& [node, read] : uses.reads) {
            if (!facts.precedes(read, firstWrite))
                issues.push_back("clause 6: " + facts.describe(read) + " reads " + graph.operationDisplayName(state) +
                                 " after " + facts.describe(firstWrite) + " writes it");
        }
    }
    OperationId previous;
    for (const auto operation : orderedEffects(graph)) {
        if (facts.at(operation).node == noNode) continue;
        if (previous && !facts.precedes(previous, operation))
            issues.push_back("clause 6: " + facts.describe(operation) + " must follow effect " + facts.describe(previous));
        previous = operation;
    }
    for (NodeId id = 0; id < facts.schedule.nodes.size(); ++id) {
        OperationId firstWrite;
        for (const auto op : facts.schedule.nodes[id].members) {
            if (!facts.locations.contains(op)) continue;
            const auto kind = graph.opKind(op);
            if (isWrite(kind) && !firstWrite) firstWrite = op;
            if (isRead(kind) && firstWrite)
                issues.push_back("clause 6: " + facts.describe(op, id) + " reads state after " + facts.describe(firstWrite, id));
        }
    }
}

void checkOwnership(const Facts& facts, Issues& issues)
{
    const auto& schedule = facts.schedule;
    for (const auto id : schedule.compute) {
        if (id >= schedule.nodes.size())
            issues.push_back("clause 7: Compute order references absent node " + std::to_string(id));
    }
    for (NodeId id = 0; id < schedule.nodes.size(); ++id) {
        const auto& members = schedule.nodes[id].members;
        if (members.empty())
            issues.push_back("clause 7: node " + std::to_string(id) + " is empty");
        else if (facts.visits[id] != 1)
            issues.push_back("clause 7: " + facts.describe(members.front(), id) + " must have exactly one Compute visit");
        for (const auto op : members) {
            if (!facts.locations.contains(op))
                issues.push_back("clause 7: " + facts.describe(op, id) + " is absent from the graph");
        }
    }
    for (const auto op : facts.graph.operations()) {
        const auto& location = facts.at(op);
        const bool compute = location.cone == Cone::Compute;
        if (location.occurrences != (compute ? 1 : 0))
            issues.push_back("clause 7: " + facts.describe(op) + " has " +
                             std::to_string(location.occurrences) + (compute ? " instead of one execution owner"
                                                                           : " owners outside its cone"));
    }
}

void checkNbaAndActivation(const Facts& facts, Issues& nbaIssues, Issues& activationIssues)
{
    const auto& graph = facts.graph;
    for (const auto& [declaration, uses] : facts.states) {
        const auto stateName = facts.describe(declaration);
        if (uses.rows.size() != 1 || !facts.locations.contains(declaration) ||
            (graph.opKind(declaration) != grh::op::registerDecl && graph.opKind(declaration) != grh::op::latch)) {
            activationIssues.push_back("activation: " + stateName + " must have exactly one state schedule row");
            continue;
        }
        const auto& row = *uses.rows.front();
        std::set<NodeId> readers;
        for (const auto& [node, op] : uses.reads) readers.insert(node);
        const auto check = [&](const auto& expected, const auto& actual, const char* source) {
            const std::set<NodeId> actualSet(actual.begin(), actual.end());
            if (expected != actualSet || actualSet.size() != actual.size())
                activationIssues.push_back("activation: " + stateName + " has incorrect " + source + " node set");
        };
        check(readers, row.readers, "reader");
        check(uses.writers, row.writers, "writer");
        // A state reader is a backward or self wake from every in-place
        // writer. The ordinary dependency check also handles member order.
        std::size_t firstWriter = noNode;
        for (const auto writer : uses.writers)
            firstWriter = std::min(firstWriter, facts.positions[writer]);
        if (firstWriter != noNode) {
            for (const auto& [reader, op] : uses.reads) {
                if (facts.positions[reader] != noNode && facts.positions[reader] > firstWriter)
                    activationIssues.push_back("wake direction: " + facts.describe(op) +
                                               " is a forward reader of in-place state " + stateName);
            }
        }
        if (!row.nba.empty()) {
            std::vector<OperationId> expected;
            for (const auto& write : uses.writes) expected.push_back(write.operation);
            if (row.nba != expected)
                nbaIssues.push_back("NBA: " + stateName + " must schedule every writer exactly once in writerOrder");
        }
        for (const auto op : row.nba) {
            if (!facts.locations.contains(op) || !isWrite(graph.opKind(op)) || stateDeclaration(graph, op) != declaration) {
                nbaIssues.push_back("NBA: " + facts.describe(op) + " is not a writer of " + stateName);
                continue;
            }
            if (facts.at(op).node != noNode)
                nbaIssues.push_back("NBA: " + facts.describe(op) + " also belongs to Compute");
            const auto operands = graph.opOperands(op);
            const auto first = graph.opKind(op) == sim::op::latchWritePort ? 0u : 1u;
            for (std::size_t i = first; i < operands.size(); ++i) {
                const auto value = operands[i];
                const auto producer = graph.valueDef(value);
                const auto node = producer ? facts.at(producer).node : noNode;
                if (node == noNode || facts.schedule.nodes[node].kind != NodeKind::Combinational)
                    nbaIssues.push_back("NBA: " + facts.describe(op) + " requires a combinational publication of " +
                                        graph.valueDisplayName(value));
            }
        }
    }
}

void checkCones(const Facts& facts, Issues& issues)
{
    const auto& graph = facts.graph;
    const auto& cones = facts.schedule.cones;
    using PhaseOrder = std::unordered_map<OperationId, std::size_t, OperationIdHash>;
    const auto phaseOrder = [&](const std::vector<OperationId>& members, std::string_view name) {
        PhaseOrder result;
        for (std::size_t i = 0; i < members.size(); ++i) {
            const auto op = members[i];
            if (!facts.locations.contains(op) || !result.emplace(op, i).second) {
                issues.push_back(std::string(name) + ": " + facts.describe(op) + " is absent or repeated");
                continue;
            }
            const auto effect = operationEffect(graph, op);
            if (effect != OpEffect::Pure && effect != OpEffect::ReadState &&
                !(name == "Event" && graph.opKind(op) == sim::op::edgeDetect))
                issues.push_back(std::string(name) + ": " + facts.describe(op) + " is not a phase calculation");
        }
        return result;
    };
    const auto event = phaseOrder(cones.event, "Event");
    const auto output = phaseOrder(cones.output, "Output");
    if (cones.activityDrivenOutputs && !cones.output.empty())
        issues.push_back("Output: activity-driven values must be calculated in Compute or Event");
    for (const auto& [operation, cone] : cones.operations) {
        if (!facts.locations.contains(operation))
            issues.push_back("cones: " + facts.describe(operation) + " is absent from the graph");
    }
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        const auto cone = facts.at(op).cone;
        if (!cones.operations.contains(op) || (isDeclaration(kind) != (cone == Cone::Declaration)) ||
            (cone == Cone::Event && !event.contains(op)) || (cone == Cone::Output && !output.contains(op)))
            issues.push_back("cones: " + facts.describe(op) + " has missing or inconsistent ownership");
        if (kind == sim::op::edgeDetect && (cone != Cone::Event || !event.contains(op)))
            issues.push_back("Event: " + facts.describe(op) + " must run in p_event");
        if (isEvent(kind) && !eventGate(graph, op).empty()) {
            const auto fire = graph.valueDef(graph.opOperands(op).front());
            if (!event.contains(fire) || facts.at(fire).cone != Cone::Event)
                issues.push_back("Event: " + facts.describe(op) + " has fire outside the Event cone");
        }
    }

    ValueSet requiredVisible;
    const auto phaseRead = [&](ValueId value, OperationId consumer, const PhaseOrder& phase, std::string_view name) {
        const auto producer = graph.valueDef(value);
        if (!producer) return;
        const auto cone = facts.at(producer).cone;
        if (cone == Cone::Compute) requiredVisible.insert(value);
        const auto location = phase.find(producer);
        if (location == phase.end()) {
            if (name == "Output" && (cone == Cone::Event || cone == Cone::Compute)) return;
            // External results are read as held values; their calls remain in Compute.
            if (cone == Cone::Compute && operationEffect(graph, producer) == OpEffect::External) return;
            issues.push_back(std::string(name) + ": " + facts.describe(producer) + " does not publish " +
                             graph.valueDisplayName(value) + " to the phase");
        } else if (consumer && location->second >= phase.at(consumer)) {
            issues.push_back(std::string(name) + ": " + facts.describe(consumer) + " reads " +
                             graph.valueDisplayName(value) + " before " + facts.describe(producer));
        }
    };
    const auto checkPhase = [&](const std::vector<OperationId>& members, const PhaseOrder& phase, std::string_view name) {
        for (const auto op : members) {
            if (phase.contains(op))
                for (const auto value : graph.opOperands(op)) phaseRead(value, op, phase, name);
        }
    };
    checkPhase(cones.event, event, "Event");
    checkPhase(cones.output, output, "Output");
    for (const auto value : graph.values()) {
        if (facts.outputs.contains(value)) phaseRead(value, {}, output, "Output");
    }
    for (const auto op : graph.operations()) {
        if (isDelayedDisplay(graph, op))
            for (const auto value : graph.opOperands(op).subspan(2)) phaseRead(value, {}, output, "Output");
    }
    ValueSet visible;
    for (const auto value : cones.visible) {
        if (!visible.insert(value).second || !requiredVisible.contains(value))
            issues.push_back("cones: excess or duplicate visible value #" + std::to_string(value.index));
    }
    for (const auto value : graph.values()) {
        if (requiredVisible.contains(value) && !visible.contains(value))
            issues.push_back("cones: " + facts.describe(graph.valueDef(value)) + " is missing visible value " +
                             graph.valueDisplayName(value));
    }
}

void checkCopies(const Facts& facts, Issues& issues)
{
    const auto& graph = facts.graph;
    OpSet copies;
    for (const auto& entry : facts.schedule.copies) {
        const auto prefix = "copies: " + facts.describe(entry.copy, entry.destination);
        if (!facts.locations.contains(entry.copy) || !facts.locations.contains(entry.original)) {
            issues.push_back(prefix + " references an absent operation");
            continue;
        }
        if (entry.copy == entry.original || !copies.insert(entry.copy).second ||
            entry.destination >= facts.schedule.nodes.size() || facts.at(entry.copy).node != entry.destination)
            issues.push_back(prefix + " must be a distinct operation in its destination");
        const auto effect = operationEffect(graph, entry.original);
        if ((effect != OpEffect::Pure && effect != OpEffect::ReadState) ||
            graph.opKind(entry.original) != graph.opKind(entry.copy) ||
            operationEffect(graph, entry.copy) != effect)
            issues.push_back(prefix + " is not a side-effect-free replica of " + facts.describe(entry.original));
    }
}

void checkBoundaries(const Facts& facts, Issues& issues)
{
    const auto& graph = facts.graph;
    const auto& schedule = facts.schedule;
    const OpSet inEvent(schedule.cones.event.begin(), schedule.cones.event.end());
    const OpSet inOutput(schedule.cones.output.begin(), schedule.cones.output.end());
    const auto values = graph.values();
    const ValueSet valueIds(values.begin(), values.end());
    std::unordered_map<ValueId, const Boundary*, ValueIdHash> rows;
    for (const auto& boundary : schedule.boundaries) {
        if (!valueIds.contains(boundary.value) || !rows.emplace(boundary.value, &boundary).second)
            issues.push_back("boundary: absent or duplicate value #" + std::to_string(boundary.value.index));
    }
    for (const auto value : values) {
        const auto operation = graph.valueDef(value);
        const auto producer = operation ? facts.at(operation).node : noNode;
        bool event = false;
        bool output = facts.outputs.contains(value);
        bool nba = false;
        std::set<NodeId> consumers;
        for (const auto& use : graph.valueUsers(value)) {
            const auto location = facts.at(use.operation);
            const bool delayed = use.operandIndex >= 2 && isDelayedDisplay(graph, use.operation);
            event |= inEvent.contains(use.operation);
            output |= delayed || inOutput.contains(use.operation);
            nba |= static_cast<bool>(location.nbaState);
            if (location.node != noNode && location.node != producer && !delayed)
                consumers.insert(location.node);
        }
        const auto row = rows.find(value);
        const bool needsBoundary = !consumers.empty() || nba || (producer != noNode && (event || output));
        const auto report = [&](std::string explanation) {
            issues.push_back("boundary: " + graph.valueDisplayName(value) +
                             (operation ? " from " + facts.describe(operation) : "") + std::move(explanation));
        };
        if (row == rows.end()) {
            if (needsBoundary) report(" is absent");
            continue;
        }
        const auto& entry = *row->second;
        const std::set<NodeId> recorded(entry.consumers.begin(), entry.consumers.end());
        if (!needsBoundary || entry.producer != producer || recorded != consumers ||
            recorded.size() != entry.consumers.size() || entry.event != event || entry.output != output || entry.nba != nba) {
            report(" has incorrect producers, consumers or phase flags");
            continue;
        }
        // Same-node operation uses are not boundary consumers. Publications
        // between Compute nodes must all point forward in the scan order.
        if (producer != noNode && facts.positions[producer] != noNode) {
            for (const auto consumer : recorded) {
                if (facts.positions[consumer] != noNode && facts.positions[consumer] <= facts.positions[producer])
                    report(" has a backward wake to node " + std::to_string(consumer));
            }
        }
    }
}

} // namespace

std::vector<std::string> verifySchedule(const Graph& graph, const Schedule& schedule, std::size_t threads)
{
    const Facts facts(graph, schedule);
    std::vector<std::array<Issues, 4>> nodes(schedule.nodes.size());
    simplify::parallelFor(schedule.nodes.size(), threads, [&](std::size_t i) {
        if (!schedule.nodes[i].members.empty())
            checkNodeEffects(facts, nodes[i][0], nodes[i][1], nodes[i][2], nodes[i][3], i);
    });
    Issues issues;
    if (schedule.partitionMode == PartitionMode::Semantic)
        checkSemanticOwnership(facts, issues);
    const auto append = [&](Issues& notes) {
        issues.insert(issues.end(), std::make_move_iterator(notes.begin()), std::make_move_iterator(notes.end()));
    };
    std::array<Issues, 9> independent;
    simplify::parallelFor(8, threads, [&](std::size_t i) {
        switch (i) {
        case 0: checkSameStateGate(facts, independent[0]); break;
        case 1: checkWriterOrder(facts, independent[1]); break;
        case 2: checkDependencies(facts, independent[2]); break;
        case 3: checkOwnership(facts, independent[3]); break;
        case 4: checkNbaAndActivation(facts, independent[4], independent[5]); break;
        case 5: checkCones(facts, independent[6]); break;
        case 6: checkCopies(facts, independent[7]); break;
        case 7: checkBoundaries(facts, independent[8]); break;
        }
    });
    append(independent[0]);
    for (std::size_t i = 0; i < 3; ++i)
        for (auto& notes : nodes) append(notes[i]);
    for (auto i : {1, 2, 3}) append(independent[i]);
    for (auto& notes : nodes) append(notes[3]);
    append(independent[4]);
    append(independent[5]);
    append(independent[6]);
    append(independent[7]);
    append(independent[8]);
    try {
        const auto tagged = readDecodeFamilies(graph);
        std::unordered_map<OperationId, const DecodeFamily*, OperationIdHash> originals;
        for (const auto& family : tagged)
            originals.emplace(family.rows.front().operation, &family);
        std::vector<uint8_t> seen(schedule.decodeFamilies.size());
        for (NodeId id = 0; id < schedule.nodes.size(); ++id) {
            const auto& node = schedule.nodes[id];
            if (!node.decodeFamily)
                continue;
            const auto index = *node.decodeFamily;
            if (index >= schedule.decodeFamilies.size() || seen[index] ||
                node.kind != NodeKind::Combinational || !node.gate.empty()) {
                issues.push_back("Invalid stage-two decoder node " + std::to_string(id));
                continue;
            }
            seen[index] = true;
            const auto& family = schedule.decodeFamilies[index];
            const auto original = family.rows.empty() ? originals.end() : originals.find(family.rows.front().operation);
            if (original == originals.end() || *original->second != family || family.rows.size() != node.members.size() ||
                !std::ranges::all_of(family.rows, [&](const auto& row) {
                    return facts.at(row.operation).node == id && facts.at(row.operation).occurrences == 1;
                }))
                issues.push_back("Stage-two decoder node lost family members: " + std::to_string(id));
        }
        if (std::ranges::find(seen, uint8_t{0}) != seen.end())
            issues.push_back("Stage-two decoder family has no owner node");
    } catch (const std::exception& error) {
        issues.push_back(error.what());
    }
    return issues;
}

} // namespace wolvrix::lib::transform::partition
