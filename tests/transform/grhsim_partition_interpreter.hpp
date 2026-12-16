#ifndef WOLVRIX_TEST_GRHSIM_PARTITION_INTERPRETER_HPP
#define WOLVRIX_TEST_GRHSIM_PARTITION_INTERPRETER_HPP

#include "grhsim_oracle.hpp"
#include "transform/grhsim-partition/partition.hpp"

#include <unordered_set>

namespace grhsim_test {
namespace staged = wolvrix::lib::transform::partition;
namespace grh = wolvrix::lib::dialect::grh;
namespace dialect = wolvrix::lib::dialect::grhsim;
namespace core = wolvrix::lib::core;

class ScheduleInterpreter : private Oracle {
public:
    using Oracle::setDpiCallback;

    enum class RepeatPolicy { Publications, StateChanges };

    enum class TriggerKind { Initial, RestoredState, Input, Value, StateReader, StateWriter, ObservablePulse };

    struct Trigger {
        TriggerKind kind;
        staged::NodeId source = staged::noNode;
        staged::NodeId target = staged::noNode;
        OperationId operation{};
        ValueId value{};
        bool fromNba = false;
    };

    struct RoundActivity {
        std::size_t executions = 0;
        std::size_t forwardStateReaders = 0;
        std::size_t forwardStateWriters = 0;
        std::size_t forwardCombinationalToWrite = 0;
        std::size_t backwardStateReaders = 0;
        std::size_t backwardStateWriters = 0;
        std::size_t backwardCombinationalToWrite = 0;
        std::size_t backwardOther = 0;
        bool stateChanged = false;
        bool eventResample = false;
        bool nbaChanged = false;

        std::size_t skippedInactive = 0;
        std::size_t skippedEvent = 0;
        bool eventSampled = false;
        bool hasEvent = false;
        bool again = false;
        bool needEvent = false;
        std::vector<Trigger> againSources;
        std::vector<Trigger> needEventSources;
        std::vector<Trigger> eventSampleSources;

        bool backward() const {
            return backwardStateReaders || backwardStateWriters || backwardCombinationalToWrite || backwardOther;
        }
    };

    ScheduleInterpreter(const core::Design& design, const core::Graph& graph,
                        const staged::Schedule& schedule, std::vector<std::string> probes,
                        bool preserveUnknowns = true, std::size_t fixedPointLimit = 256,
                        RepeatPolicy repeatPolicy = RepeatPolicy::StateChanges)
        : Oracle(graph, std::move(probes), nullptr, preserveUnknowns, &design, fixedPointLimit),
          schedule_(schedule), activity_(schedule.nodes.size(), true), executionCounts_(schedule.nodes.size()),
          positions_(schedule.nodes.size(), staged::noNode), repeatPolicy_(repeatPolicy),
          eventTwoLayer_(schedule.partitionMode == staged::PartitionMode::EventTwoLayer) {
        strictOperands_ = true;
        checkArrayReadAxes_ = true;
        for (const auto& state : schedule_.states) states_.emplace(state.declaration, &state);
        for (const auto& boundary : schedule_.boundaries) {
            auto& readers = readers_[boundary.value];
            for (const auto node : boundary.consumers)
                if (readsForActivity(schedule_.nodes.at(node), boundary.value)) readers.push_back(node);
        }
        const std::unordered_set<OperationId, core::OperationIdHash> eventOperations(
            schedule_.cones.event.begin(), schedule_.cones.event.end());
        for (const auto operation : schedule_.cones.event) {
            if (staged::isRead(graph_.opKind(operation)))
                eventStates_.insert(staged::stateDeclaration(graph_, operation));
            for (const auto operand : graph_.opOperands(operation)) {
                const auto producer = graph_.valueDef(operand);
                if ((!producer && eventTwoLayer_) || (producer && !eventOperations.contains(producer)))
                    eventInputs_.insert(operand);
            }
        }
        for (std::size_t slot = 0; slot < schedule_.compute.size(); ++slot) {
            const auto node = schedule_.compute[slot];
            positions_.at(node) = slot;
            for (const auto operation : schedule_.nodes.at(node).members) {
                const auto kind = graph_.opKind(operation);
                if (kind == dialect::op::dpicCall)
                    for (const auto result : graph_.opResults(operation))
                        cache_.emplace(result, normalizedZero(result));
                if ((kind == dialect::op::systemFunction || (eventTwoLayer_ && kind == grh::op::systemFunction)) &&
                    grh::systemFunctionEffect(graph_, operation) != "pure") {
                    for (const auto result : graph_.opResults(operation)) cache_.emplace(result, normalizedZero(result));
                    sampledNodes_.push_back(node);
                }
            }
        }
        if (eventTwoLayer_) initEventTwoLayer();
    }

    Observation eval(const std::map<std::string, uint64_t>& inputs) {
        if (eventTwoLayer_) return evalEventTwoLayer(inputs);
        roundActivity_.clear();
        pInput(inputs);
        Observation observation;
        exitStatus_.reset();
        for (std::size_t round = 0; round < 256; ++round) {
            auto& activity = roundActivity_.emplace_back();
            pEvent();
            pCompute(activity);
            if (exitStatus_) {
                observation.states = project();
                observation.effects = effects_;
                return observation;
            }
            activity.nbaChanged = pNba();
            observation.rounds.push_back(project());
            const bool computeAgain = repeatPolicy_ == RepeatPolicy::StateChanges
                ? activity.stateChanged : activity.backward() || activity.eventResample;
            if (!computeAgain && !activity.nbaChanged) {
                pOutput(observation);
                return observation;
            }
        }
        throw std::runtime_error("Stage-two event schedule did not converge");
    }

    // The same notification is used after initial state setup, by readmem,
    // and by an external snapshot loader.
    void restoreStates(const std::map<std::string, SVInt>& states) {
        for (const auto& [name, bits] : states) {
            const auto state = graph_.findOperation(name);
            const auto type = grh::stateLogicalType(graph_, state);
            auto normalized = bits.resize(type.width);
            normalized.setSigned(type.isSigned);
            if (!preserveUnknowns_ || type.domain == core::LogicDomain::TwoState) normalized.flattenUnknowns();
            state_.at(state) = std::move(normalized);
        }
        std::fill(activity_.begin(), activity_.end(), true);
        if (eventTwoLayer_) pendingEventSources_.push_back({.kind = TriggerKind::RestoredState});
    }

    std::size_t executions(staged::NodeId node) const { return executionCounts_.at(node); }
    std::optional<int> exitStatus() const { return exitStatus_; }
    const std::vector<RoundActivity>& roundActivity() const { return roundActivity_; }

private:
    enum class Source { Value, StateReader, StateWriter };

    void initEventTwoLayer() {
        pendingEventSources_.push_back({.kind = TriggerKind::Initial});
        for (const auto operation : schedule_.cones.event) {
            if (graph_.opKind(operation) == dialect::op::edgeDetect)
                eventDetectors_.push_back(operation);
        }
        for (std::size_t slot = 0; slot < schedule_.units.size(); ++slot) {
            if (schedule_.semanticOwners.at(slot) == staged::noSemanticOwner)
                emptyDemand_.insert(schedule_.units[slot]);
        }
        for (const auto id : schedule_.compute) {
            const auto& node = schedule_.nodes.at(id);
            if (!node.snEvent || node.snEvent->kind == staged::EventKind::Empty)
                throw std::runtime_error("Invalid sn_event for supernode " + std::to_string(id));
            for (const auto operation : node.members) {
                if (emptyDemand_.contains(operation))
                    throw std::runtime_error("Scheduled empty-demand operation: " +
                                             graph_.operationDisplayName(operation));
            }
        }
        observableEventPulses_ = observesEventPulses();
    }

    bool observesEventPulses() const {
        std::unordered_set<ValueId, core::ValueIdHash> pulseValues;
        const auto readAsData = [&](ValueId value) {
            if (const auto found = readers_.find(value); found != readers_.end() && !found->second.empty())
                return true;
            return std::ranges::any_of(graph_.valueUsers(value), [&](const auto& use) {
                const auto kind = graph_.opKind(use.operation);
                return schedule_.cones.operations.at(use.operation) == staged::Cone::Output ||
                       (staged::isDelayedDisplay(graph_, use.operation) && use.operandIndex >= 2) ||
                       (staged::isWrite(kind) && (use.operandIndex != 0 || kind == dialect::op::latchWritePort)) ||
                       kind == dialect::op::edgeDetect;
            });
        };
        for (const auto operation : schedule_.cones.event) {
            if (graph_.opKind(operation) != dialect::op::edgeDetect &&
                std::ranges::none_of(graph_.opOperands(operation), [&](const auto operand) {
                    return pulseValues.contains(operand);
                }))
                continue;
            for (const auto result : graph_.opResults(operation)) {
                pulseValues.insert(result);
                if (readAsData(result)) return true;
            }
        }
        for (const auto& port : graph_.outputPorts())
            if (pulseValues.contains(port.value)) return true;
        for (const auto& port : graph_.inoutPorts())
            if (pulseValues.contains(port.out) || pulseValues.contains(port.oe)) return true;
        for (const auto& probe : probes_)
            if (pulseValues.contains(graph_.findValue(probe))) return true;
        return false;
    }

    void checkEventProbes() const {
        for (const auto& probe : probes_) {
            if (const auto state = graph_.findOperation(probe); state && state_.contains(state)) continue;
            const auto value = graph_.findValue(probe);
            if (value && emptyDemand_.contains(graph_.valueDef(value)))
                throw std::runtime_error("Probe " + probe + " reads empty-demand operation " +
                                         graph_.operationDisplayName(graph_.valueDef(value)));
        }
    }

    Observation evalEventTwoLayer(const std::map<std::string, uint64_t>& inputs) {
        checkEventProbes();
        roundActivity_.clear();
        pInput(inputs);
        Observation observation;
        exitStatus_.reset();
        for (std::size_t round = 0; round < 256; ++round) {
            auto& activity = roundActivity_.emplace_back();
            if (!pendingEventSources_.empty()) {
                activity.eventSampleSources.swap(pendingEventSources_);
                activity.eventSampled = true;
                pEvent();
                activity.hasEvent = std::ranges::any_of(eventDetectors_, [&](const auto detector) {
                    return enabled(pulses_.at(graph_.opResults(detector).front()));
                });
            }
            pComputeEventTwoLayer(activity);
            if (exitStatus_) {
                observation.states = project();
                observation.effects = effects_;
                return observation;
            }
            pNbaEventTwoLayer(activity);
            if (observableEventPulses_ && activity.hasEvent)
                activity.needEventSources.push_back({.kind = TriggerKind::ObservablePulse});
            activity.again = !activity.againSources.empty();
            activity.needEvent = !activity.needEventSources.empty();
            pendingEventSources_ = activity.needEventSources;
            if (!activity.again && !activity.needEvent) {
                pOutput(observation);
                observation.rounds.push_back(observation.states);
                return observation;
            }
            // Value probes are published with the output cone after convergence.
            observation.rounds.push_back(projectStateProbes());
        }
        throw std::runtime_error("F57 event schedule did not converge");
    }

    std::map<std::string, std::string> projectStateProbes() const {
        std::map<std::string, std::string> result;
        for (const auto& name : probes_)
            if (const auto state = graph_.findOperation(name); state && state_.contains(state))
                result.emplace(name, text(state_.at(state)));
        return result;
    }

    bool readsForActivity(const staged::Node& node, ValueId value) const {
        for (const auto operation : node.members) {
            const auto kind = graph_.opKind(operation);
            auto operands = graph_.opOperands(operation);
            if (staged::isEvent(kind) && kind != dialect::op::latchWritePort) operands = operands.subspan(1);
            if (staged::isDelayedDisplay(graph_, operation)) operands = operands.first(1);
            if (std::ranges::find(operands, value) != operands.end()) return true;
        }
        return false;
    }

    void activate(staged::NodeId target, staged::NodeId source, RoundActivity* round, Source kind) {
        if (activity_.at(target)) return;
        activity_.at(target) = true;
        if (!round) return;
        const bool backward = positions_.at(target) <= positions_.at(source);
        if (kind == Source::StateReader) {
            ++(backward ? round->backwardStateReaders : round->forwardStateReaders);
        } else if (kind == Source::StateWriter) {
            ++(backward ? round->backwardStateWriters : round->forwardStateWriters);
        } else if (schedule_.nodes.at(source).kind == staged::NodeKind::Combinational &&
                   schedule_.nodes.at(target).kind == staged::NodeKind::Write) {
            ++(backward ? round->backwardCombinationalToWrite : round->forwardCombinationalToWrite);
        } else if (backward) {
            ++round->backwardOther;
        }
    }

    void activateReaders(ValueId value, staged::NodeId source = staged::noNode, RoundActivity* round = nullptr) {
        if (const auto found = readers_.find(value); found != readers_.end())
            for (const auto node : found->second) activate(node, source, round, Source::Value);
    }

    void sampleInput(ValueId value, std::string_view name, const std::map<std::string, uint64_t>& inputs) {
        const auto found = inputs.find(std::string(name));
        if (found == inputs.end()) return;
        auto bits = SVInt(graph_.valueWidth(value), found->second, graph_.valueSigned(value));
        if (!exactlyEqual(inputs_.at(value), bits)) {
            inputs_.at(value) = std::move(bits);
            activateReaders(value);
            if (eventTwoLayer_ && eventInputs_.contains(value))
                pendingEventSources_.push_back({.kind = TriggerKind::Input, .value = value});
        }
    }

    void pInput(const std::map<std::string, uint64_t>& inputs) {
        ++evaluations_;
        samples_.clear();
        effects_.clear();
        strobes_.clear();
        for (const auto& port : graph_.inputPorts()) sampleInput(port.value, port.name, inputs);
        for (const auto& port : graph_.inoutPorts()) sampleInput(port.in, port.name, inputs);
        // An eval-sampled external function can return a fresh value without
        // changing any HDL input. It is scheduled once per eval.
        for (const auto node : sampledNodes_) activity_.at(node) = true;
    }

    void evaluateData(OperationId op) {
        if (graph_.opKind(op) == wolvrix::lib::transform::simplify::fixedPoint) evaluateFixedPoint(op);
        else {
            for (const auto result : graph_.opResults(op)) {
                auto current = evaluateResult(result);
                // The oracle can return a held sample without publishing it.
                if (eventTwoLayer_) cache_.insert_or_assign(result, std::move(current));
            }
        }
    }

    void pEvent() {
        phase_ = "event";
        pulses_.clear();
        pendingHistory_.clear();
        samplingEvents_ = true;
        // Pure operations can appear in both the Event and Compute plans.
        // Use a separate value cache so round-entry samples do not publish
        // a Compute boundary or overwrite a held result.
        ValueMap compute = cache_;
        for (const auto operation : schedule_.cones.event) evaluateData(operation);
        for (const auto& [key, current] : pendingHistory_) {
            history_[key] = current;
            ++historyUpdates_;
        }
        samplingEvents_ = false;
        for (const auto operation : schedule_.cones.event) {
            if (schedule_.cones.operations.at(operation) != staged::Cone::Event) continue;
            for (const auto result : graph_.opResults(operation)) {
                const auto before = compute.find(result);
                const auto& current = cache_.at(result);
                if (before == compute.end() || !exactlyEqual(before->second, current)) activateReaders(result);
                compute.insert_or_assign(result, current);
            }
        }
        cache_ = std::move(compute);
    }

    bool gateOpen(const staged::Gate& gate) {
        return gate.empty() || std::ranges::any_of(gate, [&](const auto detector) {
            return enabled(value(graph_.opResults(detector).front()));
        });
    }

    void activateEventNode(staged::NodeId target, RoundActivity& round, Trigger trigger) {
        if (activity_.at(target)) return;
        activity_.at(target) = true;
        const auto& event = *schedule_.nodes.at(target).snEvent;
        if (event.kind == staged::EventKind::Top &&
            (trigger.fromNba || positions_.at(target) <= positions_.at(trigger.source))) {
            trigger.target = target;
            round.againSources.push_back(trigger);
        }
    }

    void applyEventWriter(OperationId operation, staged::NodeId writer, RoundActivity& round) {
        if (!write(operation, state_, true)) return;
        const auto declaration = staged::stateDeclaration(graph_, operation);
        const auto& state = *states_.at(declaration);
        const bool fromNba = writer == staged::noNode;
        round.stateChanged |= !fromNba;
        round.nbaChanged |= fromNba;
        if (eventStates_.contains(declaration))
            round.needEventSources.push_back({.kind = TriggerKind::StateReader, .source = writer,
                                              .operation = declaration, .fromNba = fromNba});
        for (const auto reader : state.readers)
            activateEventNode(reader, round, {.kind = TriggerKind::StateReader, .source = writer,
                                             .operation = declaration, .fromNba = fromNba});
        for (const auto other : state.writers)
            if (other != writer)
                activateEventNode(other, round, {.kind = TriggerKind::StateWriter, .source = writer,
                                                .operation = declaration, .fromNba = fromNba});
    }

    void publishEventValue(ValueId result, staged::NodeId source, RoundActivity& round) {
        const Trigger trigger{.kind = TriggerKind::Value, .source = source,
                              .operation = graph_.valueDef(result), .value = result};
        if (const auto found = readers_.find(result); found != readers_.end())
            for (const auto target : found->second) activateEventNode(target, round, trigger);
        if (eventInputs_.contains(result)) round.needEventSources.push_back(trigger);
    }

    void pComputeEventTwoLayer(RoundActivity& round) {
        phase_ = "compute";
        executed_.clear();
        for (const auto id : schedule_.compute) {
            if (!activity_.at(id)) {
                ++round.skippedInactive;
                continue;
            }
            const auto& node = schedule_.nodes.at(id);
            const auto& event = *node.snEvent;
            const bool edgeDriven = event.kind == staged::EventKind::Gate;
            if (edgeDriven && (!round.hasEvent || !gateOpen(event.detectors))) {
                ++round.skippedEvent;
                continue;
            }
            activity_.at(id) = false;
            ++executionCounts_.at(id);
            ++round.executions;
            for (const auto operation : node.members) {
                const auto kind = graph_.opKind(operation);
                if (staged::isWrite(kind)) {
                    applyEventWriter(operation, id, round);
                    continue;
                }
                const auto results = graph_.opResults(operation);
                const auto before = snapshotResults(results);
                if (runDataOrCall(operation, kind) && edgeDriven) activity_.at(id) = true;
                if (exitStatus_) return;
                for (std::size_t slot = 0; slot < results.size(); ++slot)
                    if (!before[slot] || !exactlyEqual(*before[slot], cache_.at(results[slot])))
                        publishEventValue(results[slot], id, round);
            }
        }
    }

    void pNbaEventTwoLayer(RoundActivity& round) {
        phase_ = "nba";
        for (const auto& state : schedule_.states)
            for (const auto writer : state.nba)
                if (round.hasEvent || graph_.opKind(writer) == dialect::op::latchWritePort)
                    applyEventWriter(writer, staged::noNode, round);
    }

    std::vector<std::optional<SVInt>> snapshotResults(std::span<const ValueId> results) const {
        std::vector<std::optional<SVInt>> before;
        for (const auto result : results) {
            const auto found = cache_.find(result);
            before.push_back(found == cache_.end() ? std::optional<SVInt>{} : found->second);
        }
        return before;
    }

    bool runDataOrCall(OperationId operation, OperationKind kind) {
        if (kind == dialect::op::systemTask) return stagedTask(operation, true, &exitStatus_);
        if (kind == dialect::op::dpicCall) return stagedCall(operation, true);
        evaluateData(operation);
        return false;
    }

    bool applyWriter(OperationId operation, staged::NodeId writer = staged::noNode, RoundActivity* round = nullptr) {
        if (!write(operation, state_, true)) return false;
        const auto declaration = staged::stateDeclaration(graph_, operation);
        const auto& state = *states_.at(declaration);
        if (round) {
            round->stateChanged = true;
            round->eventResample |= eventStates_.contains(declaration);
        }
        for (const auto reader : state.readers) activate(reader, writer, round, Source::StateReader);
        for (const auto other : state.writers)
            if (other != writer) activate(other, writer, round, Source::StateWriter);
        return true;
    }

    void pCompute(RoundActivity& round) {
        phase_ = "compute";
        executed_.clear();
        for (const auto id : schedule_.compute) {
            const auto& node = schedule_.nodes.at(id);
            if (!activity_.at(id) || !gateOpen(node.gate)) continue;
            activity_.at(id) = false;
            ++executionCounts_.at(id);
            ++round.executions;
            for (const auto operation : node.members) {
                const auto kind = graph_.opKind(operation);
                if (staged::isWrite(kind)) {
                    applyWriter(operation, id, &round);
                    continue;
                }
                const auto results = graph_.opResults(operation);
                const auto before = snapshotResults(results);
                const bool called = runDataOrCall(operation, kind);
                if (exitStatus_) return;
                if (called && !node.gate.empty()) activate(id, id, &round, Source::Value);
                for (std::size_t slot = 0; slot < results.size(); ++slot) {
                    const auto result = results[slot];
                    if (!before[slot] || !exactlyEqual(*before[slot], cache_.at(result))) {
                        activateReaders(result, id, &round);
                        round.eventResample |= eventInputs_.contains(result);
                    }
                }
            }
        }
    }

    bool pNba() {
        phase_ = "nba";
        bool changed = false;
        for (const auto& state : schedule_.states)
            for (const auto writer : state.nba) changed |= applyWriter(writer);
        return changed;
    }

    void pOutput(Observation& observation) {
        phase_ = "output";
        ValueMap compute = cache_;
        for (const auto operation : schedule_.cones.output) evaluateData(operation);
        for (const auto& port : graph_.outputPorts()) observation.outputs.emplace(port.name, text(value(port.value)));
        for (const auto& port : graph_.inoutPorts()) {
            observation.outputs.emplace(port.name + ".out", text(value(port.out)));
            observation.outputs.emplace(port.name + ".oe", text(value(port.oe)));
        }
        observeMonitor();
        outputTasks();
        observation.states = project();
        observation.effects = effects_;
        cache_ = std::move(compute);
    }

    const staged::Schedule& schedule_;
    std::vector<bool> activity_;
    std::vector<std::size_t> executionCounts_;
    std::vector<staged::NodeId> positions_;
    RepeatPolicy repeatPolicy_;
    bool eventTwoLayer_;
    bool observableEventPulses_ = false;
    std::vector<RoundActivity> roundActivity_;
    std::vector<Trigger> pendingEventSources_;
    std::vector<OperationId> eventDetectors_;
    std::unordered_set<OperationId, core::OperationIdHash> emptyDemand_;
    std::unordered_set<OperationId, core::OperationIdHash> eventStates_;
    std::unordered_set<ValueId, core::ValueIdHash> eventInputs_;
    std::unordered_map<ValueId, std::vector<staged::NodeId>, core::ValueIdHash> readers_;
    std::unordered_map<OperationId, const staged::State*, core::OperationIdHash> states_;
    std::vector<staged::NodeId> sampledNodes_;
    std::optional<int> exitStatus_;
};
} // namespace grhsim_test

#endif
