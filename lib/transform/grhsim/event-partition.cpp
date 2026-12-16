#include "event-partition.hpp"

#include "../constant_index.hpp"
#include "dialect/grh/ops.hpp"

#include <tuple>

namespace wolvrix::lib::transform::grhsim::detail {

namespace {

constexpr auto kEventOperationsCache = "grhsim.eventOperations";

struct CachedEventOperations {
    core::DesignStamp stamp;
    EventOperations events;
};

} // namespace

bool pulseLess(ValueId left, ValueId right) {
    return std::tie(left.index, left.generation) < std::tie(right.index, right.generation);
}

std::vector<ValueId> canonicalEdges(const Graph& graph, ValueId fire) {
    std::vector<ValueId> pending{fire};
    std::unordered_set<ValueId, ValueIdHash> seen;
    std::vector<ValueId> edges;
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        if (!seen.insert(value).second) continue;
        const auto producer = graph.valueDef(value);
        if (!producer) throw std::invalid_argument("Event fire has no producer");
        const auto kind = graph.opKind(producer);
        if (kind == dialect::grhsim::op::edgeDetect) {
            edges.push_back(value);
        } else if (kind == dialect::grh::op::assign || kind == dialect::grh::op::bitOr) {
            const auto inputs = graph.opOperands(producer);
            pending.insert(pending.end(), inputs.begin(), inputs.end());
        } else if (kind != dialect::grh::op::constant || !dialect::grhsim::isFire(graph, value)) {
            throw std::invalid_argument("Event fire requires a disjunction of edge pulses");
        }
    }
    std::sort(edges.begin(), edges.end(), pulseLess);
    return edges;
}

std::optional<WriteRange> staticWriteRange(const Graph& graph, OperationId writer,
                                          const LogicalType& target) {
    const auto kind = graph.opKind(writer);
    if (kind != dialect::grhsim::op::registerWriteArrayPort &&
        kind != dialect::grhsim::op::registerWriteArrayMaskPort) return std::nullopt;
    const auto operands = graph.opOperands(writer);
    const auto indexCount = operands.size() -
        (kind == dialect::grhsim::op::registerWriteArrayMaskPort ? 4 : 3);
    uint64_t begin = 0;
    uint64_t leaves = target.width / target.leafWidth();
    for (std::size_t axis = 0; axis < indexCount; ++axis) {
        const auto extent = static_cast<uint64_t>(target.shape[axis]);
        const auto index = transform::detail::boundedSimulationConstantIndex(graph, operands[axis + 2]);
        if (!index || *index >= extent) return std::nullopt;
        leaves /= extent;
        begin += *index * leaves;
    }
    return WriteRange{begin, begin + leaves};
}

bool isEventCall(const Graph& graph, OperationId op) {
    const auto kind = graph.opKind(op);
    return kind == dialect::grhsim::op::dpicCall ||
        (kind == dialect::grhsim::op::systemTask &&
         core::readAttribute<std::string>(graph, op, "procKind") != "initial");
}

bool isDelayedTask(const Graph& graph, OperationId op) {
    if (graph.opKind(op) != dialect::grhsim::op::systemTask) return false;
    const auto name = core::readAttribute<std::string>(graph, op, "name");
    return name == "strobe" || name == "monitor";
}

OperationId readState(const Graph& graph, OperationId op) {
    const auto kind = graph.opKind(op);
    if (!dialect::grh::isRegisterReadPortKind(kind) && kind != dialect::grh::op::latchReadPort) return {};
    return graph.findOperation(core::readAttribute<std::string>(
        graph, op, kind == dialect::grh::op::latchReadPort ? "latchSymbol" : "regSymbol").value());
}

EventOperations::EventOperations(const Graph& graph) {
    const auto less = [](const auto& left, const auto& right) {
        return std::lexicographical_compare(left.begin(), left.end(), right.begin(), right.end(), pulseLess);
    };
    std::map<std::vector<ValueId>, std::size_t, decltype(less)> ids(less);
    std::unordered_map<ValueId, std::size_t, ValueIdHash> fireIds;
    gates.push_back({{}, true});
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        const bool writer = dialect::grhsim::isWriter(kind);
        if (!writer && !isEventCall(graph, op)) continue;
        std::size_t gate = 0;
        if (writer ? kind != dialect::grhsim::op::latchWritePort
                   : core::readAttribute<bool>(graph, op, "eventDriven").value_or(false)) {
            const auto fire = graph.opOperands(op).front();
            const auto [cached, fresh] = fireIds.try_emplace(fire);
            if (fresh) {
                auto edges = canonicalEdges(graph, fire);
                const auto [id, inserted] = ids.try_emplace(edges, gates.size());
                if (inserted) gates.push_back({std::move(edges), false});
                cached->second = id->second;
            }
            gate = cached->second;
        }
        gateOf.emplace(op, gate);
        if (writer) {
            const auto target = dialect::grhsim::writerTarget(graph, op);
            auto& state = states[target.index];
            state.first = target;
            state.second.push_back({core::readAttribute<int64_t>(graph, op, "writerOrder").value(), op, gate});
        }
    }
    for (auto& [index, state] : states) {
        auto& [target, writers] = state;
        std::sort(writers.begin(), writers.end(), [](const auto& left, const auto& right) {
            return left.order < right.order;
        });
        if (writers.size() < 3) continue;
        std::unordered_set<std::size_t> seen;
        std::optional<std::size_t> previous;
        for (const auto& writer : writers) {
            if (previous == writer.gate) continue;
            previous = writer.gate;
            if (!seen.insert(writer.gate).second) {
                interleaved.insert(target);
                break;
            }
        }
    }
}

void cacheEventOperations(core::SessionStore& session, const Graph& graph, EventOperations events) {
    session.insert_or_assign(kEventOperationsCache,
        std::make_unique<core::SessionSlotValue<CachedEventOperations>>(
            CachedEventOperations{core::DesignStamp::capture(graph), std::move(events)}));
}

EventOperations takeEventOperations(core::SessionStore& session, const Graph& graph) {
    auto cached = session.extract(kEventOperationsCache);
    if (!cached.empty()) {
        auto* slot = dynamic_cast<core::SessionSlotValue<CachedEventOperations>*>(cached.mapped().get());
        if (slot && slot->value.stamp.matches(graph)) return std::move(slot->value.events);
    }
    return EventOperations(graph);
}

void moveWritersToNba(Graph& graph, std::span<const OperationId> writers) {
    std::unordered_map<ValueId, ValueId, ValueIdHash> constants;
    std::unordered_map<ValueId, ValueId, ValueIdHash> heldSnapshots;
    std::vector<std::string> snapshotOwners;
    for (const auto writer : writers) {
        const Owner path{"nba"};
        const auto inputs = graph.opOperands(writer);
        std::vector<ValueId> replacements(inputs.begin(), inputs.end());
        // Keep the event fire operand unchanged so the collected gates remain valid.
        const auto begin = graph.opKind(writer) == dialect::grhsim::op::latchWritePort ? 0u : 1u;
        for (std::size_t slot = begin; slot < replacements.size(); ++slot) {
            const auto input = replacements[slot];
            const auto producer = graph.valueDef(input);
            if (!producer) continue;
            const auto kind = graph.opKind(producer);
            if (kind == dialect::grh::op::constant) {
                const auto source = ownerView(graph, producer);
                if (!source.empty() && source[0] == "nba") continue;
                const auto [entry, inserted] = constants.try_emplace(input);
                if (inserted) {
                    const auto clone = cloneOperation(graph, producer, {}, path);
                    entry->second = graph.opResults(clone).front();
                }
                replacements[slot] = entry->second;
            } else if (kind == dialect::grhsim::op::dpicCall) {
                const auto [entry, inserted] = heldSnapshots.try_emplace(input);
                if (inserted) {
                    const auto source = ownerView(graph, producer);
                    Owner snapshotOwner{"compute"};
                    if (source.size() == 3) {
                        snapshotOwner.push_back("nba_held_" + std::to_string(input.index));
                        snapshotOwner.push_back("node_held");
                        snapshotOwners.push_back(snapshotOwner[1]);
                    }
                    entry->second = makeOperation(graph, producer, dialect::grh::op::assign,
                                                  graph.valueLogicalType(input), std::span(&input, 1));
                    graph.setAttr(graph.valueDef(entry->second), kPartition, snapshotOwner);
                }
                replacements[slot] = entry->second;
            }
        }
        rewirePartitionOperands(graph, writer, replacements);
        graph.setAttr(writer, kPartition, path);
    }
    if (!snapshotOwners.empty()) {
        auto order = std::get<std::vector<std::string>>(*graph.metadata(kComputePartitionOrder));
        order.insert(order.end(), std::make_move_iterator(snapshotOwners.begin()),
                     std::make_move_iterator(snapshotOwners.end()));
        graph.setMetadata(kComputePartitionOrder, std::move(order));
    }
}

namespace {

struct Members {
    std::optional<std::size_t> gate;
    bool writer = false;
    bool resultCall = false;
    bool voidCall = false;
};

std::string inspectPartitions(const Graph& graph, const EventOperations* cachedEvents,
                              std::vector<std::string>& kinds, std::vector<std::string>& gates) {
    const auto order = std::get<std::vector<std::string>>(*graph.metadata(kComputePartitionOrder));
    std::optional<EventOperations> collectedEvents;
    const auto& events = cachedEvents ? *cachedEvents : collectedEvents.emplace(graph);
    const auto invalid = order.size();
    std::unordered_map<std::string_view, std::size_t> ordinal;
    for (std::size_t i = 0; i < order.size(); ++i) ordinal.emplace(order[i], i);
    const auto operations = graph.operations();
    uint32_t last = 0;
    for (const auto op : operations) last = std::max(last, op.index);
    std::vector<std::size_t> owners(static_cast<std::size_t>(last) + 1, invalid);
    std::vector<Members> members(order.size());
    std::unordered_map<OperationId, std::size_t, OperationIdHash> lastRead;
    std::vector<std::size_t> gateRepresentative(events.gates.size(), invalid);
    const auto fail = [&](OperationId op, std::string message) {
        return message + " at " + graph.operationDisplayName(op);
    };
    for (const auto op : operations) {
        const auto path = ownerView(graph, op);
        if (path.empty() || path[0] != "compute") continue;
        const auto i = ordinal.at(path[1]);
        owners[op.index] = i;
        if (const auto state = readState(graph, op)) lastRead[state] = std::max(lastRead[state], i);
        const auto gate = events.gateOf.find(op);
        if (gate == events.gateOf.end()) continue;
        auto& group = members[i];
        if (group.gate && group.gate != gate->second)
            return fail(op, "Multiple event gates in Compute supernode " + order[i]);
        group.gate = gate->second;
        gateRepresentative[gate->second] = std::min(gateRepresentative[gate->second], i);
        if (dialect::grhsim::isWriter(graph.opKind(op))) group.writer = true;
        else if (graph.opResults(op).empty()) group.voidCall = true;
        else group.resultCall = true;
        if (group.resultCall && (group.writer || group.voidCall))
            return fail(op, "Result call shares a Compute supernode with a writer or void call");
    }
    const bool scheduled = graph.metadata(kNbaPartitioned).has_value();
    for (const auto& [index, state] : events.states) {
        const auto& [target, writers] = state;
        const bool nba = owners[writers.front().op.index] == invalid;
        if (events.interleaved.contains(target) && !nba)
            return fail(writers.front().op, "Interleaved writer gates require NBA");
        if (nba && !scheduled && !events.interleaved.contains(target))
            return fail(writers.front().op, "Unexpected NBA writer before Compute scheduling");
        std::optional<std::size_t> previousGate;
        std::size_t previousOwner = 0;
        for (const auto& writer : writers) {
            const auto id = owners[writer.op.index];
            if ((id == invalid) != nba)
                return fail(writer.op, "State writers are split between Compute and NBA");
            if (nba) continue;
            if (previousGate == writer.gate && id != previousOwner)
                return fail(writer.op, "State writers with the same gate are split across supernodes");
            if (previousGate && previousGate != writer.gate && id <= previousOwner)
                return fail(writer.op, "Compute supernodes contradict writerOrder");
            if (scheduled && lastRead.contains(target) && lastRead.at(target) > id)
                return fail(writer.op, "An in-place state write precedes a Compute read");
            previousGate = writer.gate;
            previousOwner = id;
        }
    }
    for (const auto op : operations) {
        const auto id = owners[op.index];
        if (id == invalid) continue;
        const auto& group = members[id];
        if (!group.gate) continue;
        const auto kind = graph.opKind(op);
        const auto effect = operationEffect(graph, op);
        if (!events.gateOf.contains(op) && effect != OpEffect::Pure && effect != OpEffect::ReadState)
            return fail(op, "Ungated effect shares event supernode " + order[id]);
        const bool held = kind == dialect::grhsim::op::dpicCall && group.resultCall;
        for (const auto value : graph.opResults(op)) {
            if (graph.valueIsOutput(value) || graph.valueIsInout(value)) {
                if (!held) return fail(op, "Event supernode publishes a pure output");
            }
            for (const auto& use : graph.valueUsers(value)) {
                const auto path = ownerView(graph, use.operation);
                if (!path.empty() && path[0] == "nba")
                    return fail(op, "NBA operand must be published by a combination supernode");
                if (held) continue;
                if (owners[use.operation.index] != id || (use.operandIndex >= 2 && isDelayedTask(graph, use.operation)))
                    return fail(op, "External use of a value from event supernode " + order[id]);
            }
        }
    }
    for (std::size_t i = 0; i < members.size(); ++i) {
        const auto& group = members[i];
        kinds.emplace_back(!group.gate ? "combination" : group.writer ? "write" : "call");
        gates.emplace_back(!group.gate ? "" : *group.gate == 0 ? "always" : order[gateRepresentative[*group.gate]]);
    }
    return {};
}

} // namespace

std::string verifyEventPartitions(const Graph& graph) {
    std::vector<std::string> kinds, gates;
    if (auto problem = inspectPartitions(graph, nullptr, kinds, gates); !problem.empty()) return problem;
    if (graph.metadata(kComputePartitionKinds) != std::optional<AttributeValue>(std::move(kinds)) ||
        graph.metadata(kComputePartitionGates) != std::optional<AttributeValue>(std::move(gates)))
        return "Compute event partition metadata contradicts its members";
    return {};
}

void recordEventPartitions(Graph& graph) {
    recordEventPartitions(graph, EventOperations(graph));
}

void recordEventPartitions(Graph& graph, const EventOperations& events) {
    std::vector<std::string> kinds, gates;
    if (auto problem = inspectPartitions(graph, &events, kinds, gates); !problem.empty())
        throw std::invalid_argument(problem);
    graph.setMetadata(kComputePartitionKinds, std::move(kinds));
    graph.setMetadata(kComputePartitionGates, std::move(gates));
}

} // namespace wolvrix::lib::transform::grhsim::detail
