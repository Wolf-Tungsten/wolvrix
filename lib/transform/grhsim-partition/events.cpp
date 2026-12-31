#include "transform/grhsim-partition/events.hpp"

#include "../grhsim-simplify/local-rules.hpp"
#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

constexpr TopReasons reasonBit(TopReason reason)
{
    return static_cast<TopReasons>(reason);
}

bool detectorLess(OperationId lhs, OperationId rhs)
{
    return lhs.index < rhs.index;
}

struct GateLess {
    bool operator()(const Gate& lhs, const Gate& rhs) const
    {
        return std::ranges::lexicographical_compare(lhs, rhs, detectorLess);
    }
};

class EventSets {
public:
    explicit EventSets(std::vector<Event>& events) : events_(events)
    {
        for (std::size_t i = topEvent + 1; i < events.size(); ++i)
            gates_.emplace(events[i].detectors, static_cast<EventId>(i));
    }

    EventId intern(Gate detectors)
    {
        const auto [entry, inserted] = gates_.try_emplace(detectors, static_cast<EventId>(events_.size()));
        if (inserted)
            events_.push_back({EventKind::Gate, std::move(detectors)});
        return entry->second;
    }

    EventId join(EventId lhs, EventId rhs)
    {
        if (lhs == rhs || rhs == emptyEvent || lhs == topEvent)
            return lhs;
        if (lhs == emptyEvent || rhs == topEvent)
            return rhs;
        if (lhs > rhs)
            std::swap(lhs, rhs);
        const auto pair = (std::uint64_t{lhs} << 32) | rhs;
        if (const auto previous = joins_.find(pair); previous != joins_.end())
            return previous->second;
        const auto& first = events_[lhs].detectors;
        const auto& second = events_[rhs].detectors;
        Gate merged;
        merged.reserve(first.size() + second.size());
        std::ranges::set_union(first, second, std::back_inserter(merged), detectorLess);
        const auto result = intern(std::move(merged));
        joins_.emplace(pair, result);
        return result;
    }

private:
    std::vector<Event>& events_;
    std::map<Gate, EventId, GateLess> gates_;
    std::unordered_map<std::uint64_t, EventId> joins_;
};

bool isIdentityCopy(const Graph& graph, OperationId operation, ValueId result)
{
    const auto kind = graph.opKind(operation);
    if (kind != grh::op::assign && kind != grh::op::concat && kind != grh::op::replicate &&
        kind != grh::op::sliceStatic)
        return false;
    const auto operands = graph.opOperands(operation);
    if (operands.size() != 1 || !graph.sameValueType(operands.front(), result))
        return false;
    if (kind == grh::op::replicate)
        return readAttribute<int64_t>(graph, operation, "rep") == 1;
    if (kind == grh::op::sliceStatic)
        return readAttribute<int64_t>(graph, operation, "sliceStart") == 0 &&
               readAttribute<int64_t>(graph, operation, "sliceEnd") == graph.valueWidth(result) - 1;
    return true;
}

ValueId traceCopyRoot(const Graph& graph, ValueId root,
                      std::map<OperationKind, std::size_t>* copyHops)
{
    const auto operationCount = graph.operations().size();
    std::size_t hops = 0;
    while (!graph.valueIsInput(root)) {
        const auto producer = graph.valueDef(root);
        if (!producer || !isIdentityCopy(graph, producer, root))
            break;
        if (++hops > operationCount)
            throw std::invalid_argument("Cyclic SSA copies at " + graph.valueDisplayName(root));
        if (copyHops)
            ++(*copyHops)[graph.opKind(producer)];
        root = graph.opOperands(producer).front();
    }
    return root;
}

std::pair<EventId, TopReasons> selfEvent(const Graph& graph, OperationId operation, EventSets& sets,
                                        const DetectorIdentities* detectorIdentities)
{
    const auto kind = graph.opKind(operation);
    if (kind == sim::op::latchWritePort)
        return {topEvent, reasonBit(TopReason::LatchWrite)};
    if (isWrite(kind) || isCall(kind)) {
        auto detectors = eventGate(graph, operation);
        if (detectorIdentities && !detectors.empty()) {
            for (auto& detector : detectors) {
                const auto* identity = detectorIdentities->find(detector);
                if (!identity)
                    throw std::invalid_argument("No identity for " + graph.operationDisplayName(detector));
                detector = identity->representative;
            }
            std::ranges::sort(detectors, detectorLess);
            detectors.erase(std::ranges::unique(detectors).begin(), detectors.end());
        }
        if (!detectors.empty())
            return {sets.intern(std::move(detectors)), 0};
        return {topEvent, reasonBit(TopReason::UngatedCall)};
    }
    if (kind == sim::op::systemFunction && operationEffect(graph, operation) == OpEffect::External)
        return {topEvent, reasonBit(TopReason::SystemFunction)};
    return {emptyEvent, 0};
}

template <typename Callback>
void forEachOutputValue(const Graph& graph, Callback visit)
{
    for (const auto& port : graph.outputPorts())
        visit(port.value);
    for (const auto& port : graph.inoutPorts()) {
        visit(port.out);
        visit(port.oe);
    }
}
} // namespace

const DetectorIdentity* DetectorIdentities::find(OperationId detector) const noexcept
{
    const auto entry = entries_.find(detector);
    return entry == entries_.end() ? nullptr : &entry->second;
}

ValueId canonicalCopyRoot(const Graph& graph, ValueId value)
{
    return traceCopyRoot(graph, value, nullptr);
}

DetectorIdentities collectDetectorIdentities(const Graph& graph)
{
    DetectorIdentities result;
    std::map<std::tuple<uint32_t, uint32_t, std::string>, OperationId> representatives;
    for (const auto detector : graph.operations()) {
        if (graph.opKind(detector) != sim::op::edgeDetect)
            continue;
        const auto source = graph.opOperands(detector).front();
        const auto root = traceCopyRoot(graph, source, &result.copyHops_);
        auto edge = readAttribute<std::string>(graph, detector, "edge").value();
        const auto representative = representatives.try_emplace(
            std::tuple{root.index, root.generation, std::move(edge)}, detector).first->second;
        result.entries_.emplace(detector, DetectorIdentity{source, root, representative});
    }
    return result;
}

DetectorRootKind detectorRootKind(const Graph& graph, ValueId value)
{
    if (graph.valueIsInput(value) || (graph.valueIsInout(value) &&
        std::ranges::any_of(graph.inoutPorts(), [&](const InoutPort& port) { return port.in == value; })))
        return DetectorRootKind::InputPort;
    if (const auto producer = graph.valueDef(value)) {
        const auto kind = graph.opKind(producer);
        if (kind == grh::op::registerReadPort || kind == grh::op::registerReadArrayPort)
            return DetectorRootKind::RegisterRead;
        if (kind == grh::op::latchReadPort)
            return DetectorRootKind::LatchRead;
        if (kind == grh::op::constant)
            return DetectorRootKind::Constant;
        if (operationEffect(graph, producer) == OpEffect::Pure)
            return DetectorRootKind::Combinational;
    }
    return DetectorRootKind::Other;
}

std::string_view detectorRootKindName(DetectorRootKind kind)
{
    switch (kind) {
    case DetectorRootKind::InputPort: return "input_port";
    case DetectorRootKind::RegisterRead: return "register_read";
    case DetectorRootKind::LatchRead: return "latch_read";
    case DetectorRootKind::Constant: return "constant";
    case DetectorRootKind::Combinational: return "combinational";
    case DetectorRootKind::Other: return "other";
    }
    return {};
}

bool EventAnalysis::Slot::isDelayedUse(std::size_t operandIndex) const noexcept
{
    return delayedDisplay && operandIndex >= 2;
}

bool EventAnalysis::Slot::isComputeUse(std::size_t operandIndex) const noexcept
{
    return compute && !isDelayedUse(operandIndex);
}

TopReasons EventAnalysis::Slot::outsideUserReasons(std::size_t operandIndex, bool outputLocal) const noexcept
{
    TopReasons reasons = outputLocal ? 0 : outputReasons;
    if (event && !outputLocal)
        reasons |= reasonBit(TopReason::EventCone);
    if (isDelayedUse(operandIndex) && !outputLocal)
        reasons |= reasonBit(TopReason::DelayedDisplay);
    return reasons;
}

const EventAnalysis::Slot* EventAnalysis::lookup(OperationId operation) const noexcept
{
    if (!operation || operation.graph != graph_ || !operations_ || operation.index >= operations_->size())
        return nullptr;
    const auto& slot = (*operations_)[operation.index];
    return slot.generation == operation.generation ? &slot : nullptr;
}

const OperationEvents* EventAnalysis::find(OperationId operation) const noexcept
{
    const auto* slot = lookup(operation);
    return slot && slot->compute ? &slot->events : nullptr;
}

bool EventAnalysis::isComputeUse(OperationId consumer, std::size_t operandIndex) const noexcept
{
    const auto* slot = lookup(consumer);
    return slot && slot->isComputeUse(operandIndex);
}

TopReasons EventAnalysis::outsideUserReasons(OperationId consumer, std::size_t operandIndex) const noexcept
{
    const auto* slot = lookup(consumer);
    if (!slot)
        return 0;
    const auto offset = slot->outputUseOffset;
    const bool outputLocal = offset < outputRecomputableUses_.size() &&
                             outputRecomputableUses_[offset + operandIndex];
    return slot->outsideUserReasons(operandIndex, outputLocal);
}

std::string_view topReasonName(TopReason reason)
{
    switch (reason) {
    case TopReason::EventCone: return "event_cone";
    case TopReason::OutputConeOrPort: return "output_cone_or_port";
    case TopReason::LatchWrite: return "latch_write";
    case TopReason::UngatedCall: return "ungated_call";
    case TopReason::SystemFunction: return "system_function";
    case TopReason::DelayedDisplay: return "delayed_display";
    }
    return {};
}

bool eventContains(const Event& superset, const Event& subset)
{
    if (superset.kind == EventKind::Top || subset.kind == EventKind::Empty)
        return true;
    return superset.kind == EventKind::Gate && subset.kind == EventKind::Gate &&
           std::ranges::includes(superset.detectors, subset.detectors, detectorLess);
}

void EventAnalysis::propagateEvents(std::span<const NodeId> reverseTopological,
                                     std::span<EventId> demands,
                                     std::span<const std::vector<NodeId>> consumers)
{
    EventSets sets(events_);
    for (const auto node : reverseTopological) {
        for (const auto consumer : consumers[node]) {
            demands[node] = sets.join(demands[node], demands[consumer]);
            if (demands[node] == topEvent)
                break;
        }
    }
}

void EventAnalysis::joinEvents(std::span<const std::pair<std::size_t, EventId>> inputs,
                               std::span<EventId> demands)
{
    EventSets sets(events_);
    for (const auto& [node, event] : inputs)
        demands[node] = sets.join(demands[node], event);
}

// A Cones copy may have been edited or repartitioned. Match the exact inputs
// read by analyzeEvents, including every live owner's phase, before reuse.
struct ConeAnalysisCache {
    uint64_t instance;
    GraphId graph;
    uint64_t revision;
    uint64_t mutation;
    std::shared_ptr<const std::vector<OperationId>> order;
    std::mutex mutex;
    struct Snapshot {
        std::vector<Cone> owners;
        std::vector<OperationId> event;
        std::vector<OperationId> output;
        std::vector<uint8_t> recomputable;
        bool local;
        std::optional<DetectorIdentities> identities;
        EventAnalysis analysis;

        bool matches(const Cones& cones, const std::vector<Cone>& phases,
                     const DetectorIdentities* detectors) const {
            return owners == phases && event == cones.event && output == cones.output &&
                   local == cones.outputPhaseLocal && recomputable == cones.outputRecomputable &&
                   identities.has_value() == (detectors != nullptr) &&
                   (!detectors || identities->entries() == detectors->entries());
        }
    };
    std::optional<Snapshot> snapshot;

    ConeAnalysisCache(const Graph& g, std::vector<OperationId> sorted)
        : instance(g.owner().instanceId()), graph(g.id()), revision(g.owner().revision()),
          mutation(g.mutationEpoch()), order(std::make_shared<const std::vector<OperationId>>(std::move(sorted))) {}

    bool matches(const Graph& g) const {
        return instance == g.owner().instanceId() && graph == g.id() &&
               revision == g.owner().revision() && mutation == g.mutationEpoch();
    }
};

std::shared_ptr<ConeAnalysisCache> makeConeAnalysisCache(const Graph& graph, std::vector<OperationId> order)
{
    return std::make_shared<ConeAnalysisCache>(graph, std::move(order));
}

EventAnalysis analyzeEvents(const Graph& graph, const Cones& cones,
                            const DetectorIdentities* detectorIdentities)
{
    EventAnalysis result;
    result.graph_ = graph.id();
    result.events_ = {{EventKind::Empty, {}}, {EventKind::Top, {}}};
    const auto operations = graph.operations();
    if (operations.empty())
        return result;
    const auto maxIndex = std::ranges::max(operations, {}, &OperationId::index).index;
    // Scatter once in map iteration order. Graph-local generation-zero IDs
    // cover the normal case. Resolve other generations by their complete IDs.
    std::vector<Cone> phases(static_cast<std::size_t>(maxIndex) + 1, Cone::Declaration);
    for (const auto& [op, cone] : cones.operations)
        if (op.graph == graph.id() && !op.generation && op.index <= maxIndex)
            phases[op.index] = cone;
    for (const auto op : operations) {
        if (!op.generation) continue;
        const auto it = cones.operations.find(op);
        phases[op.index] = it == cones.operations.end() ? Cone::Declaration : it->second;
    }
    auto* cache = cones.analysisCache.get();
    if (cache && !cache->matches(graph)) cache = nullptr;
    if (cache) {
        std::lock_guard lock(cache->mutex);
        if (cache->snapshot && cache->snapshot->matches(cones, phases, detectorIdentities))
            return cache->snapshot->analysis;
    }
    auto storage = std::make_shared<std::vector<EventAnalysis::Slot>>(phases.size());
    auto& slots = *storage;
    result.operations_ = std::move(storage);
    for (const auto operation : operations) {
        auto& slot = slots[operation.index];
        slot.generation = operation.generation;
        const auto phase = phases[operation.index];
        slot.compute = phase == Cone::Compute;
        slot.event = phase == Cone::Event;
        slot.output = phase == Cone::Output;
    }
    // A shared producer can have a distinct computation in each phase.
    for (const auto operation : cones.event)
        slots[operation.index].event = true;
    for (const auto operation : cones.output)
        slots[operation.index].output = true;

    forEachOutputValue(graph, [&](ValueId value) {
        if (const auto producer = graph.valueDef(value)) {
            auto& slot = slots[producer.index];
            if (slot.output && !isOutputPhaseRecomputable(cones, producer))
                slot.outputReasons |= reasonBit(TopReason::OutputConeOrPort);
            if (slot.compute && !isOutputPhaseRecomputable(cones, producer)) {
                slot.events.userEvent = topEvent;
                slot.events.topReasons |= reasonBit(TopReason::OutputConeOrPort);
            }
        }
    });

    EventSets sets(result.events_);
    result.order_ = cache ? cache->order : std::make_shared<const std::vector<OperationId>>(topologicalOperations(graph));
    const auto& topological = *result.order_;
    for (auto position = topological.rbegin(); position != topological.rend(); ++position) {
        const auto operation = *position;
        auto& consumer = slots[operation.index];
        if (!consumer.compute && !consumer.output && !consumer.event)
            continue;
        consumer.delayedDisplay = isDelayedDisplay(graph, operation);
        const auto operands = graph.opOperands(operation);
        if (cones.outputPhaseLocal && !operands.empty() && (consumer.event || consumer.output || consumer.delayedDisplay)) {
            consumer.outputUseOffset = result.outputRecomputableUses_.size();
            for (const auto operand : operands)
                result.outputRecomputableUses_.push_back(isOutputPhaseRecomputable(cones, graph.valueDef(operand)));
        }
        if (consumer.output && !consumer.outputReasons)
            consumer.outputReasons = reasonBit(TopReason::OutputConeOrPort);
        if (consumer.compute) {
            auto [ownEvent, ownReason] = selfEvent(graph, operation, sets, detectorIdentities);
            // Only an unconditional, stateless result can be recomputed on
            // demand. A conditional call may have to retain a previous value.
            if (cones.outputPhaseLocal && ownEvent == topEvent && graph.opKind(operation) == sim::op::dpicCall &&
                consumer.events.userEvent > topEvent && !consumer.event && !consumer.output &&
                !graph.opResults(operation).empty() && simplify::constantEnable(graph, operands[1]) &&
                !readAttribute<bool>(graph, operation, "eventDriven").value_or(true) &&
                readAttribute<bool>(graph, operation, "grhsim.stateless").value_or(false)) {
                const auto process = readAttribute<std::string>(graph, operation, "procKind");
                if (process == "always" || process == "always_comb") {
                    ownEvent = consumer.events.userEvent;
                    ownReason = 0;
                }
            }
            consumer.events.selfEvent = ownEvent;
            consumer.effectReason = ownReason;
            if (ownEvent != emptyEvent) {
                consumer.events.userEvent = ownEvent;
                consumer.events.computeUserEvent = ownEvent;
                consumer.events.topReasons = 0;
            }
        }
        for (std::size_t i = 0; i < operands.size(); ++i) {
            const auto producerOp = graph.valueDef(operands[i]);
            if (!producerOp)
                continue;
            auto& producer = slots[producerOp.index];
            if (producer.output && !isOutputPhaseRecomputable(cones, producerOp)) {
                // Output can serve both port publication and delayed task arguments.
                producer.outputReasons |= consumer.outputReasons;
                if (consumer.isDelayedUse(i))
                    producer.outputReasons |= reasonBit(TopReason::DelayedDisplay);
            }
            if (!producer.compute)
                continue;
            if (consumer.isComputeUse(i)) {
                producer.events.userEvent = sets.join(producer.events.userEvent, consumer.events.userEvent);
                producer.events.computeUserEvent = sets.join(producer.events.computeUserEvent,
                                                             consumer.events.computeUserEvent);
                producer.events.topReasons |= consumer.events.topReasons | consumer.effectReason;
            }
            if (const auto outside = result.outsideUserReasons(operation, i)) {
                producer.events.userEvent = topEvent;
                producer.events.topReasons |= outside;
            }
        }
    }
    if (cache) {
        std::lock_guard lock(cache->mutex);
        cache->snapshot.emplace(ConeAnalysisCache::Snapshot{
            std::move(phases), cones.event, cones.output, cones.outputRecomputable, cones.outputPhaseLocal,
            detectorIdentities ? std::optional(*detectorIdentities) : std::nullopt, result});
    }
    return result;
}

EventCensus collectEventCensus(const Graph& graph, const Cones& cones, const EventAnalysis& analysis)
{
    EventCensus census;
    census.userEvents.resize(analysis.eventCount());
    const auto check = [&](const OperationEvents& producer, EventId userEvent) {
        if (producer.selfEvent != emptyEvent)
            return;
        ++census.invariantCheckedEdges;
        if (producer.userEvent != userEvent &&
            !eventContains(analysis.event(producer.userEvent), analysis.event(userEvent)))
            ++census.invariantViolations;
    };

    struct Use {
        ValueId value;
        bool compute;
        bool outside;
    };
    std::vector<Use> uses;
    for (const auto consumer : graph.operations()) {
        const auto* events = analysis.find(consumer);
        if (events) {
            ++census.computeOperations;
            ++census.selfEvents[static_cast<std::size_t>(analysis.event(events->selfEvent).kind)];
            ++census.userEvents[events->userEvent];
            if (events->selfEvent == emptyEvent && events->userEvent == topEvent) {
                ++census.topReasonCombinations[events->topReasons];
                const bool returnsToGate = analysis.event(events->computeUserEvent).kind == EventKind::Gate;
                const bool outputOnly = events->hasTopReason(TopReason::OutputConeOrPort) &&
                                        events->topReasons == reasonBit(TopReason::OutputConeOrPort);
                census.returnsToGate += returnsToGate;
                census.outputOnly += outputOnly;
                census.outputOnlyReturningToGate += outputOnly && returnsToGate;
            }
        }

        uses.clear();
        const auto operands = graph.opOperands(consumer);
        for (std::size_t i = 0; i < operands.size(); ++i) {
            const bool compute = analysis.isComputeUse(consumer, i);
            const bool outside = analysis.outsideUserReasons(consumer, i) != 0;
            if (compute || outside)
                uses.push_back({operands[i], compute, outside});
        }
        if (uses.size() > 1)
            std::ranges::sort(uses, {}, [](const Use& use) { return use.value.index; });
        for (std::size_t i = 0; i < uses.size();) {
            const auto value = uses[i].value;
            bool compute = false;
            bool outside = false;
            do {
                compute |= uses[i].compute;
                outside |= uses[i].outside;
                ++i;
            } while (i < uses.size() && uses[i].value == value);
            const auto* producer = analysis.find(graph.valueDef(value));
            if (!producer)
                continue;
            if (outside)
                check(*producer, topEvent);
            if (compute) {
                check(*producer, events->userEvent);
                if (producer->userEvent != events->userEvent)
                    ++census.crossEventEdges[{producer->userEvent, events->userEvent}];
            }
        }
    }
    forEachOutputValue(graph, [&](ValueId value) {
        const auto definition = graph.valueDef(value);
        if (const auto* producer = analysis.find(definition);
            producer && !isOutputPhaseRecomputable(cones, definition))
            check(*producer, topEvent);
    });
    return census;
}

} // namespace wolvrix::lib::transform::partition
