#include "verify-events.hpp"

#include "core/attributes.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <cstdint>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;

constexpr std::array<std::string_view, 6> checkNames{
    "ownership", "rule1", "rule2", "rule3", "activation", "two_layer"
};
constexpr std::array<std::string_view, 6> checkPrefixes{
    "ownership", "rule 1", "rule 2", "rule 3", "activation", "two-layer"
};

std::string describeNode(const EventScheduleView& view, NodeId node, OperationId op)
{
    if (node != noNode)
        return "sn=" + std::to_string(node);
    return op && op.index < view.nbaStates.size() && view.nbaStates[op.index] ?
        "sn=NBA" : "sn=none";
}

template <typename Callback>
void forEachPureUse(const Graph& graph, const EventScheduleView& view, OperationId op, Callback visit)
{
    const auto* events = view.analysis.find(op);
    if (!events || events->selfEvent != emptyEvent)
        return;
    const bool outputLocal = isOutputPhaseRecomputable(view.schedule.cones, op);
    for (const auto value : graph.opResults(op)) {
        for (const auto& use : graph.valueUsers(value)) {
            if (view.analysis.isComputeUse(use.operation, use.operandIndex))
                visit(value, use.operation, TopReasons{});
            if (const auto outside = view.analysis.outsideUserReasons(use.operation, use.operandIndex))
                visit(value, use.operation, outside);
        }
        if (!outputLocal && (graph.valueIsOutput(value) ||
            (graph.valueIsInout(value) && std::ranges::any_of(graph.inoutPorts(), [&](const auto& port) {
                return port.out == value || port.oe == value;
            }))))
            visit(value, OperationId{}, static_cast<TopReasons>(TopReason::OutputConeOrPort));
    }
}

std::string_view outsideReason(TopReasons reasons)
{
    for (const auto reason : topReasonKinds) {
        if (reasons & static_cast<TopReasons>(reason))
            return topReasonName(reason);
    }
    return "outside";
}

void checkOutputPublications(const Graph& graph, const EventScheduleView& view, EventVerification& result)
{
    const auto& publications = view.schedule.cones.outputPublications;
    std::unordered_set<ValueId, ValueIdHash> pending(publications.begin(), publications.end());
    const auto report = [&](ValueId value, std::string_view reason) {
        const auto producer = graph.valueDef(value);
        const auto owner = producer ? view.owners[producer.index] : noNode;
        result.add(EventCheck::Rule2, reason, describeMember(graph, view, owner, producer) +
                   " value=" + graph.valueDisplayName(value));
    };
    for (const auto& boundary : view.schedule.boundaries) {
        if (!boundary.output)
            continue;
        const auto producer = graph.valueDef(boundary.value);
        if (!pending.erase(boundary.value) || view.owners[producer.index] == noNode ||
            view.owners[producer.index] != boundary.producer)
            report(boundary.value, "invalid_output_publication");
    }
    for (const auto value : publications)
        if (pending.contains(value))
            report(value, "missing_output_publication");
}

} // namespace

void checkEventDecodeFamilies(const Graph& graph, const Schedule& schedule, EventVerification& result,
                              const EventAnalysis* analysis)
{
    std::vector<NodeId> ownerBoxes(schedule.decodeFamilies.size(), noNode);
    std::unordered_set<OperationId, OperationIdHash> rowsSeen;
    for (NodeId box = 0; box < schedule.nodes.size(); ++box) {
        const auto& node = schedule.nodes[box];
        if (node.decodeFamily)
            result.add(EventCheck::TwoLayer, "invalid_decode_owner_box",
                       "sn=" + std::to_string(box) + " uses the legacy decoder owner field");
        if (node.decodeFamilies.empty()) continue;
        const std::unordered_set<OperationId, OperationIdHash> members(node.members.begin(), node.members.end());
        for (const auto family : node.decodeFamilies) {
            const auto label = "ownerBox=" + std::to_string(box) + " family=" + std::to_string(family);
            if (family >= ownerBoxes.size() || ownerBoxes[family] != noNode) {
                result.add(EventCheck::TwoLayer, "invalid_decode_owner_box", label);
                continue;
            }
            ownerBoxes[family] = box;
            for (const auto& row : schedule.decodeFamilies[family].rows) {
                const auto op = " op=" + std::to_string(row.operation.index);
                if (!rowsSeen.insert(row.operation).second)
                    result.add(EventCheck::TwoLayer, "overlapping_decode_families", label + op);
                if (!members.contains(row.operation))
                    result.add(EventCheck::TwoLayer, "split_decode_family", label + op);
            }
        }
    }

    if (!analysis && schedule.decodeFamilies.empty()) return;
    std::vector<DecodeFamily> activeFamilies;
    try {
        activeFamilies = readDecodeFamilies(graph);
    } catch (const std::invalid_argument& error) {
        result.add(EventCheck::TwoLayer, "invalid_decode_rows", error.what());
        return;
    }
    if (!analysis && !schedule.semanticOwners.empty()) {
        std::unordered_map<OperationId, bool, OperationIdHash> activeOperations;
        const auto count = std::min(schedule.units.size(), schedule.semanticOwners.size());
        for (std::size_t i = 0; i < count; ++i)
            activeOperations.emplace(schedule.units[i], schedule.semanticOwners[i] != noSemanticOwner);
        for (auto& family : activeFamilies)
            std::erase_if(family.rows, [&](const auto& row) {
                const auto found = activeOperations.find(row.operation);
                return found == activeOperations.end() || !found->second;
            });
        std::erase_if(activeFamilies, [](const auto& family) { return family.rows.empty(); });
    }
    std::unordered_map<ValueId, const DecodeFamily*, ValueIdHash> expected;
    for (auto& family : activeFamilies) {
        if (analysis)
            std::erase_if(family.rows, [&](const auto& row) {
                const auto* events = analysis->find(row.operation);
                return !events || events->userEvent == emptyEvent;
            });
        if (!family.rows.empty())
            expected.emplace(family.input, &family);
    }

    for (std::size_t id = 0; id < schedule.decodeFamilies.size(); ++id) {
        const auto familyLabel = " family=" + std::to_string(id);
        if (ownerBoxes[id] == noNode)
            result.add(EventCheck::TwoLayer, "invalid_decode_owner_box", "sn=none" + familyLabel);
        const auto& family = schedule.decodeFamilies[id];
        const auto source = expected.find(family.input);
        const auto sameRows = [&] {
            if (source == expected.end() || family.rows.empty()) return false;
            if (analysis) return *source->second == family;
            const auto& candidates = source->second->rows;
            return std::ranges::adjacent_find(family.rows, std::greater_equal{}, &DecodeRow::constant) ==
                       family.rows.end() && std::ranges::all_of(family.rows, [&](const auto& row) {
                const auto found = std::ranges::lower_bound(candidates, row.constant, {}, &DecodeRow::constant);
                return found != candidates.end() && *found == row;
            });
        };
        if (!sameRows()) {
            result.add(EventCheck::TwoLayer, "invalid_decode_rows", "decoder rows differ from annotated comparisons" +
                       familyLabel);
            continue;
        }
        expected.erase(source);
    }
    for (const auto& family : activeFamilies) {
        if (!family.rows.empty() && expected.contains(family.input))
            result.add(EventCheck::TwoLayer, "missing_decode_family",
                       "first_op=" + std::to_string(family.rows.front().operation.index));
    }
}

namespace {

void checkSemanticOwnership(const Graph& graph, const Schedule& schedule, const EventScheduleView& view,
                            EventVerification& result)
{
    const bool eventTwoLayer = schedule.partitionMode == PartitionMode::EventTwoLayer;
    result.hasSemanticOwnership = eventTwoLayer || schedule.partitionMode == PartitionMode::Semantic ||
                                  !schedule.semanticOwners.empty();
    if (!result.hasSemanticOwnership)
        return;

    if (eventTwoLayer && !schedule.capacity)
        result.add(EventCheck::TwoLayer, "invalid_capacity", "K=0");

    const auto describe = [&](OperationId op) {
        const auto node = view.analysis.find(op) ? view.owners[op.index] : noNode;
        return describeMember(graph, view, node, op);
    };
    if (schedule.semanticOwners.size() != schedule.units.size())
        result.add(EventCheck::TwoLayer, "owner_count",
                   "sn=none op=none event=unknown units=" + std::to_string(schedule.units.size()) +
                   " roots=" + std::to_string(schedule.semanticOwners.size()));

    std::vector<bool> seen(view.owners.size());
    std::vector<std::size_t> rootCounts(schedule.nodes.size());
    const auto count = std::min(schedule.units.size(), schedule.semanticOwners.size());
    for (std::size_t i = 0; i < count; ++i) {
        const auto op = schedule.units[i];
        if (!view.analysis.find(op) || seen[op.index]) {
            result.add(EventCheck::TwoLayer, "invalid_unit", describe(op));
            continue;
        }
        seen[op.index] = true;
        const auto root = schedule.semanticOwners[i];
        if (eventTwoLayer && view.analysis.find(op)->userEvent == emptyEvent) {
            if (root != noSemanticOwner)
                result.add(EventCheck::TwoLayer, "empty_demand_has_root", describe(op));
            continue;
        }
        if (root >= count || schedule.semanticOwners[root] != root ||
            !view.analysis.find(schedule.units[root])) {
            result.add(EventCheck::TwoLayer, "invalid_root", describe(op) +
                       " semantic_root=" + std::to_string(root));
            continue;
        }
        const auto rootOp = schedule.units[root];
        const auto node = view.owners[op.index];
        if (node != view.owners[rootOp.index] || view.nbaStates[op.index] != view.nbaStates[rootOp.index])
            result.add(EventCheck::TwoLayer, "split_semantic_node",
                       describe(op) + " root " + describe(rootOp));
        if (i == root && node != noNode)
            ++rootCounts[node];
    }

    for (const auto op : graph.operations()) {
        const auto* events = view.analysis.find(op);
        if (events && events->userEvent != emptyEvent && !seen[op.index])
            result.add(EventCheck::TwoLayer, "missing_owner", describe(op));
    }
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        const auto& box = schedule.nodes[node];
        const auto roots = rootCounts[node];
        const auto limit = schedule.capacityLimit();
        const auto cluster = box.oversizedSemanticRoots;
        const bool withinCapacity = cluster ? roots == cluster && roots > limit : roots <= limit;
        const bool eventCapacity = schedule.capacity != 0 && withinCapacity &&
                                   (!cluster || schedule.eventContract);
        if (eventTwoLayer ? (roots == 0 || !eventCapacity) : !withinCapacity) {
            const auto first = box.members.empty() ? OperationId{} : box.members.front();
            result.add(EventCheck::TwoLayer, "box_capacity",
                       describeMember(graph, view, node, first) +
                       " roots=" + std::to_string(roots) + " K=" + std::to_string(limit) +
                       " oversized_cluster_roots=" + std::to_string(cluster));
        }
    }
    if (eventTwoLayer) {
        checkEventDecodeFamilies(graph, schedule, result, &view.analysis);
        return;
    }
    for (const auto& family : schedule.decodeFamilies) {
        if (family.rows.empty())
            continue;
        const auto root = family.rows.front().operation;
        for (const auto& row : family.rows) {
            const auto op = row.operation;
            if (!view.analysis.find(root) || !view.analysis.find(op) ||
                view.owners[root.index] == noNode || view.owners[op.index] != view.owners[root.index])
                result.add(EventCheck::TwoLayer, "split_decode_family",
                           describe(op) + " first " + describe(root));
        }
    }
}

} // namespace

std::string_view eventCheckName(EventCheck check)
{
    return checkNames[static_cast<std::size_t>(check)];
}

void EventVerification::add(EventCheck check, std::string_view reason, std::string detail)
{
    const auto index = static_cast<std::size_t>(check);
    ++counts[index];
    auto& reasonCount = reasons[{check, std::string(reason)}];
    if (++reasonCount <= diagnosticLimit)
        diagnostics.push_back(std::string(checkPrefixes[index]) + ": reason=" +
                              std::string(reason) + " " + std::move(detail));
}

std::string describeEvent(const Graph& graph, const EventScheduleView& view, EventId id)
{
    const auto& event = view.analysis.event(id);
    if (event.kind == EventKind::Top)
        return "⊤";
    if (event.kind == EventKind::Empty)
        return "∅";
    std::string text = "{";
    for (const auto detector : event.detectors) {
        if (text.size() > 1)
            text += ", ";
        const auto* identity = view.identities.find(detector);
        text += readAttribute<std::string>(graph, detector, "edge").value() + " " +
                graph.valueDisplayName(identity->root);
    }
    return text + "}";
}

std::string describeMember(const Graph& graph, const EventScheduleView& view, NodeId node, OperationId op)
{
    const auto* events = view.analysis.find(op);
    const auto event = node < view.nodeEvents.size() ? describeEvent(graph, view, view.nodeEvents[node]) :
                       events ? describeEvent(graph, view, events->selfEvent) : "unknown";
    auto text = describeNode(view, node, op) + " op=";
    text += op ? graph.operationDisplayName(op) : "none";
    text += " event=" + event;
    return text;
}

EventVerification verifyScheduleEvents(const Graph& graph, const Schedule& schedule, std::size_t diagnosticLimit,
                                       std::size_t threads)
{
    EventVerification result;
    result.diagnosticLimit = diagnosticLimit;
    const auto identities = collectDetectorIdentities(graph);
    auto analysis = analyzeEvents(graph, schedule.cones, &identities);
    const auto operations = graph.operations();
    const auto slots = operations.empty() ? 0 :
        static_cast<std::size_t>(std::ranges::max(operations, {}, &OperationId::index).index) + 1;
    std::vector<NodeId> owners(slots, noNode);
    std::vector<OperationId> nbaStates(slots);
    std::vector<uint32_t> memberships(slots);
    std::vector<EventId> nodeEvents(schedule.nodes.size());
    EventScheduleView view{schedule, analysis, identities, owners, nbaStates, nodeEvents};

    std::vector<OperationId> firstEffect(schedule.nodes.size());
    std::vector<std::pair<std::size_t, EventId>> mixedEvents;
    std::vector<std::pair<NodeId, OperationId>> invalidMembers;
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        for (const auto op : schedule.nodes[node].members) {
            const auto* events = analysis.find(op);
            if (!events) {
                invalidMembers.emplace_back(node, op);
                continue;
            }
            ++memberships[op.index];
            if (owners[op.index] == noNode)
                owners[op.index] = node;
            if (events->selfEvent == emptyEvent)
                continue;
            if (!firstEffect[node]) {
                firstEffect[node] = op;
                nodeEvents[node] = events->selfEvent;
            } else if (nodeEvents[node] != events->selfEvent) {
                mixedEvents.emplace_back(node, events->selfEvent);
                result.add(EventCheck::Rule1, "mixed_self_events",
                           describeMember(graph, view, node, firstEffect[node]) +
                           " self=" + describeEvent(graph, view, nodeEvents[node]) +
                           " conflicts_with_op=" + graph.operationDisplayName(op) +
                           " self=" + describeEvent(graph, view, events->selfEvent));
            }
        }
    }
    analysis.joinEvents(mixedEvents, nodeEvents);
    for (const auto& state : schedule.states) {
        for (const auto op : state.nba) {
            if (!analysis.find(op)) {
                result.add(EventCheck::Ownership, "non_compute_nba_member",
                           "sn=NBA op=" + graph.operationDisplayName(op) + " event=unknown");
                continue;
            }
            ++memberships[op.index];
            nbaStates[op.index] = state.declaration;
        }
    }

    // Only unanchored supernodes inherit events. NBA consumers retain each
    // write's self event even though they execute after the Compute order.
    std::vector<std::vector<NodeId>> readers(schedule.nodes.size());
    // Both demand propagation and Rule 2 use the same outgoing edges.
    // Keep repeated uses in graph order for counters and diagnostics.
    struct Edge {
        OperationId producer;
        ValueId value;
        OperationId user;
        TopReasons outside;
    };
    std::vector<std::vector<Edge>> edges(schedule.nodes.size());
    simplify::parallelFor(schedule.nodes.size(), threads, [&](NodeId node) {
        auto& next = readers[node];
        for (const auto op : schedule.nodes[node].members) {
            forEachPureUse(graph, view, op, [&](ValueId value, OperationId user, TopReasons outside) {
                if (outside) {
                    edges[node].push_back({op, value, user, outside});
                    if (!firstEffect[node]) nodeEvents[node] = topEvent;
                    return;
                }
                const auto reader = owners[user.index];
                const bool remote = reader != noNode && reader != node;
                if (remote || nbaStates[user.index]) edges[node].push_back({op, value, user, outside});
                if (remote && !firstEffect[node]) next.push_back(reader);
            });
        }
        std::ranges::sort(next);
        next.erase(std::ranges::unique(next).begin(), next.end());
    });
    std::vector<std::pair<std::size_t, EventId>> nbaDemand;
    for (NodeId node = 0; node < edges.size(); ++node) {
        if (firstEffect[node]) continue;
        for (const auto& edge : edges[node])
            if (!edge.outside && nbaStates[edge.user.index])
                nbaDemand.emplace_back(node, analysis.find(edge.user)->selfEvent);
    }
    analysis.joinEvents(nbaDemand, nodeEvents);

    // Kahn's algorithm on reversed edges visits downstream nodes first.
    // If a malformed order leaves a pure cycle, components still receive the
    // reachable demand from fixed nodes and sinks using monotone propagation.
    std::vector<std::vector<NodeId>> producers(schedule.nodes.size());
    std::vector<std::size_t> pending(schedule.nodes.size());
    std::vector<NodeId> reverseOrder;
    reverseOrder.reserve(schedule.nodes.size());
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        pending[node] = readers[node].size();
        if (pending[node] == 0)
            reverseOrder.push_back(node);
        for (const auto reader : readers[node])
            producers[reader].push_back(node);
    }
    for (std::size_t i = 0; i < reverseOrder.size(); ++i) {
        for (const auto producer : producers[reverseOrder[i]]) {
            if (--pending[producer] == 0)
                reverseOrder.push_back(producer);
        }
    }
    analysis.propagateEvents(reverseOrder, nodeEvents, readers);
    if (reverseOrder.size() != schedule.nodes.size()) {
        std::vector<NodeId> cyclic;
        for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
            if (pending[node])
                cyclic.push_back(node);
        }
        std::vector<EventId> previous;
        do {
            previous = nodeEvents;
            analysis.propagateEvents(cyclic, nodeEvents, readers);
        } while (nodeEvents != previous);
    }
    if (schedule.partitionMode == PartitionMode::EventTwoLayer) {
        for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
            const auto& box = schedule.nodes[node];
            if (!box.snEvent || *box.snEvent != analysis.event(nodeEvents[node]) || nodeEvents[node] == emptyEvent) {
                const auto first = box.members.empty() ? OperationId{} : box.members.front();
                result.add(EventCheck::Rule1, "stored_sn_event", describeMember(graph, view, node, first));
            }
        }
    }

    for (const auto& [node, op] : invalidMembers)
        result.add(EventCheck::Ownership, "non_compute_member", describeMember(graph, view, node, op));
    for (const auto op : operations) {
        const auto* events = analysis.find(op);
        if (!events)
            continue;
        const auto owner = owners[op.index];
        if (events->userEvent == emptyEvent && memberships[op.index] != 0) {
            result.add(EventCheck::Ownership, "empty_demand_scheduled",
                       describeMember(graph, view, owner, op) + " user_event=∅ memberships=" +
                       std::to_string(memberships[op.index]));
        } else if (events->userEvent != emptyEvent && memberships[op.index] != 1) {
            const auto reason = memberships[op.index] == 0 ? "missing_live_member" : "multiple_owners";
            result.add(EventCheck::Ownership, reason, describeMember(graph, view, owner, op) +
                       " user_event=" + describeEvent(graph, view, events->userEvent) +
                       " memberships=" + std::to_string(memberships[op.index]));
        }
    }
    for (const auto& copy : schedule.copies) {
        const auto* original = analysis.find(copy.original);
        const auto* replica = analysis.find(copy.copy);
        if (!original || !replica || original->selfEvent != emptyEvent ||
            replica->selfEvent != emptyEvent)
            result.add(EventCheck::Ownership, "effectful_or_invalid_copy",
                       describeMember(graph, view, copy.destination, copy.copy) + " original " +
                       describeMember(graph, view, original ? owners[copy.original.index] : noNode,
                                      copy.original) +
                       " self=" + (original ? describeEvent(graph, view, original->selfEvent) : "unknown") +
                       " copy_self=" + (replica ? describeEvent(graph, view, replica->selfEvent) : "unknown"));
    }

    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        for (const auto& [op, value, user, outside] : edges[node]) {
            const auto check = [&](NodeId reader, EventId demand, std::string_view destination) {
                const auto source = nodeEvents[node];
                const auto edgeDomain = analysis.event(demand).kind == EventKind::Gate;
                result.topToGate += source == topEvent && edgeDomain;
                const bool legacyTopToGate = schedule.nodes[node].kind == NodeKind::Combinational &&
                                             schedule.nodes[node].gate.empty() && edgeDomain;
                result.legacyTopToGate += legacyTopToGate;
                if (source == demand || eventContains(analysis.event(source), analysis.event(demand)))
                    return;
                result.legacyTopToGateViolations += legacyTopToGate;
                const auto reason = outside ? destination : demand == topEvent ? "consumer_top" :
                                    "consumer_gate_not_subset";
                const auto target = outside ?
                    "sn=external op=" + (user ? graph.operationDisplayName(user) : std::string("port")) +
                    " event=⊤ sink=" + std::string(destination) :
                    describeMember(graph, view, reader, user);
                result.add(EventCheck::Rule2, reason, describeMember(graph, view, node, op) +
                           " value=" + graph.valueDisplayName(value) + " -> " + target);
            };
            if (outside) {
                check(noNode, topEvent, outsideReason(outside));
                continue;
            }
            const auto reader = owners[user.index];
            if (reader != noNode && reader != node)
                check(reader, nodeEvents[reader], {});
            if (nbaStates[user.index])
                check(noNode, analysis.find(user)->selfEvent, "NBA");
        }
    }
    if (schedule.cones.outputPhaseLocal)
        checkOutputPublications(graph, view, result);
    verifyEventOrder(graph, schedule, view, result);
    checkSemanticOwnership(graph, schedule, view, result);
    return result;
}

} // namespace wolvrix::lib::transform::partition
