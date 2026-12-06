#ifndef WOLVRIX_TEST_GRHSIM_STAGE2_INTERPRETER_HPP
#define WOLVRIX_TEST_GRHSIM_STAGE2_INTERPRETER_HPP

#include "grhsim_oracle.hpp"
#include "transform/grhsim-stage2/stage2.hpp"

namespace grhsim_test {
namespace staged = wolvrix::lib::transform::stage2;
namespace grh = wolvrix::lib::dialect::grh;
namespace dialect = wolvrix::lib::dialect::grhsim;
namespace core = wolvrix::lib::core;

class ScheduleInterpreter : private Oracle {
public:
    using Oracle::setDpiCallback;

    ScheduleInterpreter(const core::Design& design, const core::Graph& graph,
                        const staged::Schedule& schedule, std::vector<std::string> probes,
                        bool preserveUnknowns = true, std::size_t fixedPointLimit = 256)
        : Oracle(graph, std::move(probes), nullptr, preserveUnknowns, &design, fixedPointLimit),
          schedule_(schedule), activity_(schedule.nodes.size(), true), executionCounts_(schedule.nodes.size()) {
        strictOperands_ = true;
        for (const auto& state : schedule_.states) states_.emplace(state.declaration, &state);
        for (const auto& boundary : schedule_.boundaries) {
            auto& readers = readers_[boundary.value];
            for (const auto node : boundary.consumers)
                if (readsForActivity(schedule_.nodes.at(node), boundary.value)) readers.push_back(node);
        }
        for (const auto node : schedule_.compute) {
            for (const auto operation : schedule_.nodes.at(node).members) {
                const auto kind = graph_.opKind(operation);
                if (kind == dialect::op::dpicCall)
                    for (const auto result : graph_.opResults(operation))
                        cache_.emplace(result, normalizedZero(result));
                if (kind == dialect::op::systemFunction && grh::systemFunctionEffect(graph_, operation) != "pure") {
                    for (const auto result : graph_.opResults(operation)) cache_.emplace(result, normalizedZero(result));
                    sampledNodes_.push_back(node);
                }
            }
        }
    }

    Observation eval(const std::map<std::string, uint64_t>& inputs) {
        pInput(inputs);
        Observation observation;
        exitStatus_.reset();
        for (std::size_t round = 0; round < 256; ++round) {
            pEvent();
            const bool computeChanged = pCompute();
            if (exitStatus_) {
                observation.states = project();
                observation.effects = effects_;
                return observation;
            }
            const bool nbaChanged = pNba();
            observation.rounds.push_back(project());
            if (!computeChanged && !nbaChanged) {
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
    }

    std::size_t executions(staged::NodeId node) const { return executionCounts_.at(node); }
    std::optional<int> exitStatus() const { return exitStatus_; }

private:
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

    void activateReaders(ValueId value) {
        if (const auto found = readers_.find(value); found != readers_.end())
            for (const auto node : found->second) activity_.at(node) = true;
    }

    void sampleInput(ValueId value, std::string_view name, const std::map<std::string, uint64_t>& inputs) {
        const auto found = inputs.find(std::string(name));
        if (found == inputs.end()) return;
        auto bits = SVInt(graph_.valueWidth(value), found->second, graph_.valueSigned(value));
        if (!exactlyEqual(inputs_.at(value), bits)) {
            inputs_.at(value) = std::move(bits);
            activateReaders(value);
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
        if (graph_.opKind(op) == wolvrix::lib::transform::stage1::fixedPoint) evaluateFixedPoint(op);
        else
            for (const auto result : graph_.opResults(op)) evaluateResult(result);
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

    bool applyWriter(OperationId operation, staged::NodeId writer = staged::noNode) {
        if (!write(operation, state_, true)) return false;
        const auto declaration = staged::stateDeclaration(graph_, operation);
        const auto& state = *states_.at(declaration);
        for (const auto reader : state.readers) activity_.at(reader) = true;
        for (const auto other : state.writers)
            if (other != writer) activity_.at(other) = true;
        return true;
    }

    bool pCompute() {
        phase_ = "compute";
        executed_.clear();
        bool changed = false;
        for (const auto id : schedule_.compute) {
            const auto& node = schedule_.nodes.at(id);
            if (!activity_.at(id) || !gateOpen(node.gate)) continue;
            activity_.at(id) = false;
            ++executionCounts_.at(id);
            for (const auto operation : node.members) {
                const auto kind = graph_.opKind(operation);
                if (staged::isWrite(kind)) {
                    changed |= applyWriter(operation, id);
                    continue;
                }
                const auto results = graph_.opResults(operation);
                std::vector<std::optional<SVInt>> before;
                for (const auto result : results) {
                    const auto found = cache_.find(result);
                    before.push_back(found == cache_.end() ? std::optional<SVInt>{} : found->second);
                }
                bool called = false;
                if (kind == dialect::op::systemTask) called = stagedTask(operation, true, &exitStatus_);
                else if (kind == dialect::op::dpicCall) called = stagedCall(operation, true);
                else evaluateData(operation);
                if (exitStatus_) return changed;
                if (called && !node.gate.empty()) activity_.at(id) = true;
                for (std::size_t slot = 0; slot < results.size(); ++slot)
                    if (!before[slot] || !exactlyEqual(*before[slot], cache_.at(results[slot]))) activateReaders(results[slot]);
            }
        }
        return changed;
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
    std::unordered_map<ValueId, std::vector<staged::NodeId>, core::ValueIdHash> readers_;
    std::unordered_map<OperationId, const staged::State*, core::OperationIdHash> states_;
    std::vector<staged::NodeId> sampledNodes_;
    std::optional<int> exitStatus_;
};
} // namespace grhsim_test

#endif
