#ifndef WOLVRIX_TEST_GRHSIM_ORACLE_HPP
#define WOLVRIX_TEST_GRHSIM_ORACLE_HPP

// Test-only logical observations. No emitter layout, optimizer evaluator or
// SessionStore artifact is used by the unpartitioned reference. The candidate
// interpreter separately consumes ownership and the published NBA schedule.
#include "core/op_definition.hpp"
#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim/nba-schedule.hpp"
#include "transform/grhsim/validation.hpp"
#include "slang/numeric/SVInt.h"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <fstream>
#include <functional>
#include <map>
#include <set>

namespace grhsim_test {
namespace sim = wolvrix::lib::transform::grhsim;
using ::wolvrix::lib::core::OperationKind;
using slang::SVInt;

struct Observation {
    std::map<std::string, std::string> outputs, states;
    std::vector<std::map<std::string, std::string>> rounds;
    std::vector<std::string> effects;
    friend bool operator==(const Observation& left, const Observation& right) {
        // Dead-state elimination may remove rounds with no observable change.
        // Preserve the sequence of projected changes and every external effect.
        const auto changes = [](auto rounds) {
            rounds.erase(std::unique(rounds.begin(), rounds.end()), rounds.end());
            return rounds;
        };
        return left.outputs == right.outputs && left.states == right.states &&
            left.effects == right.effects && changes(left.rounds) == changes(right.rounds);
    }
};

class Oracle {
public:
    using DpiCallback = std::function<std::vector<SVInt>(std::string_view, std::span<const SVInt>)>;

    void setDpiCallback(DpiCallback callback) { dpiCallback_ = std::move(callback); }

    explicit Oracle(const ::wolvrix::lib::core::Graph& graph, std::vector<std::string> probes = {}, const sim::NbaSchedule* schedule = nullptr,
                    bool preserveUnknowns = false)
        : graph_(graph), probes_(std::move(probes)), schedule_(schedule), preserveUnknowns_(preserveUnknowns) { init(); }

    Oracle(const ::wolvrix::lib::core::Graph& graph, std::vector<std::string> probes, const sim::NbaSchedule* schedule,
                    bool preserveUnknowns, const ::wolvrix::lib::core::Design* stagedDesign,
                    std::size_t fixedPointLimit = 256)
        : graph_(graph), probes_(std::move(probes)), schedule_(schedule), preserveUnknowns_(preserveUnknowns),
          stagedDesign_(stagedDesign), fixedPointLimit_(fixedPointLimit) { init(); }

    void init() {
        state_.clear(); history_.clear(); pendingHistory_.clear(); held_.clear(); samples_.clear();
        inputs_.clear(); cache_.clear(); effects_.clear(); random_ = 417; evaluations_ = 0; historyUpdates_ = 0;
        taskPrevious_.clear(); initialTasks_.clear(); monitorSite_ = {}; monitorValues_.clear();
        monitorPending_ = false; strobes_.clear();
        heldSamples_.clear(); pulses_.clear(); phase_.clear(); samplingEvents_ = false;
        for (const auto& port : graph_.inputPorts()) inputs_.emplace(port.value, SVInt(graph_.valueWidth(port.value), 0, graph_.valueSigned(port.value)));
        if (stagedDesign_) {
            for (const auto& port : graph_.inoutPorts()) inputs_.emplace(port.in, normalizedZero(port.in));
            fixedPointValues_.clear();
            callPrevious_.clear();
        }
        for (const auto op : graph_.operations()) {
            if (graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerDecl && graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::latch) continue;
            const auto type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph_, op);
            if (type.kind != ::wolvrix::lib::core::ValueType::Logic) throw std::runtime_error("Oracle fixture requires Logic state");
            SVInt bits(type.width, 0, type.isSigned);
            for (const auto& step : ::wolvrix::lib::dialect::grh::stateInitSpec(graph_, op)) {
                if (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Constant) bits = literal(step.value, type.width, type.isSigned);
                else if (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Fill) {
                    const auto rows = type.width / type.leafWidth();
                    const auto begin = step.start.value_or(0), count = step.count.value_or(rows - begin);
                    for (int64_t row = begin; row < begin + count; ++row)
                        bits.set(row * type.leafWidth() + type.leafWidth() - 1, row * type.leafWidth(), literal(step.value, type.leafWidth(), type.isSigned));
                } else throw std::runtime_error("Oracle fixture initializer is not const/fill");
            }
            if (stagedDesign_ && type.domain == ::wolvrix::lib::core::LogicDomain::TwoState) bits.flattenUnknowns();
            if (!preserveUnknowns_) bits.flattenUnknowns();
            state_.emplace(op, bits);
        }
        // All fixture event cones use the legacy statically evaluable subset.
        for (const auto op : graph_.operations()) {
            if (graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect)
                history_["edge/" + std::to_string(op.index)] = !zero(literal(::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "prevInit").value(), 1, false));
            if (stagedDesign_ && graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) {
                const auto initial = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "prevInit").value();
                history_["edge/" + std::to_string(op.index)] = enabled(literal(initial, 1, false));
            }
            if (const auto edges = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge")) {
                const auto args = graph_.opOperands(op);
                for (std::size_t i = 0; i < edges->size(); ++i) {
                    const auto event = args[args.size() - edges->size() + i];
                    history_[rawKey(event)] = !zero(value(event));
                }
            }
        }
        cache_.clear(); effects_.clear(); samples_.clear();
    }

    Observation eval(const std::map<std::string, uint64_t>& inputs) {
        if (stagedDesign_) return evalStaged(inputs);
        for (const auto& port : graph_.inputPorts()) {
            const auto found = inputs.find(port.name);
            if (found != inputs.end()) inputs_[port.value] = SVInt(graph_.valueWidth(port.value), found->second, graph_.valueSigned(port.value));
        }
        ++evaluations_; samples_.clear(); effects_.clear(); strobes_.clear();
        if (const auto stage = sim::simulationStage(graph_); !stage.empty() && stage != "converted")
            return partitionEval();
        Observation observation;
        for (uint32_t round = 0; round < 64; ++round) {
            cache_.clear(); executed_.clear(); pendingHistory_.clear(); pulses_.clear(); samplingEvents_ = true;
            for (const auto op : graph_.operations()) {
                const auto kind = graph_.opKind(op);
                if ((kind == ::wolvrix::lib::dialect::grh::op::systemFunction || kind == ::wolvrix::lib::dialect::grhsim::op::systemFunction) &&
                    ::wolvrix::lib::dialect::grh::systemFunctionEffect(graph_, op) != "pure")
                    for (const auto result : graph_.opResults(op)) value(result);
                if (kind == ::wolvrix::lib::dialect::grh::op::dpicCall || kind == ::wolvrix::lib::dialect::grhsim::op::dpicCall) call(op);
                if (kind == ::wolvrix::lib::dialect::grh::op::systemTask || kind == ::wolvrix::lib::dialect::grhsim::op::systemTask) task(op);
            }
            observeMonitor();
            auto next = state_;
            std::vector<::wolvrix::lib::core::OperationId> writers;
            for (const auto op : graph_.operations())
                if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind(op)) || graph_.opKind(op) == ::wolvrix::lib::dialect::grh::op::latchWritePort || ::wolvrix::lib::dialect::grhsim::isWriter(graph_.opKind(op))) writers.push_back(op);
            std::sort(writers.begin(), writers.end(), [&](auto a, auto b) {
                const auto left = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, a, "writerOrder").value();
                const auto right = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, b, "writerOrder").value();
                return left != right ? left < right : a.index < b.index;
            });
            bool needsNextRound = false;
            for (const auto op : writers) needsNextRound |= write(op, next);
            // Every detector samples history once, even when all consumers are disabled.
            for (const auto op : graph_.operations())
                if (graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) value(graph_.opResults(op)[0]);
            for (const auto& [key, current] : pendingHistory_) { history_[key] = current; ++historyUpdates_; }
            samplingEvents_ = false;
            state_ = std::move(next); cache_.clear();
            observation.rounds.push_back(project());
            if (!needsNextRound) break;
            if (round == 63) throw std::runtime_error("Oracle fixture did not converge");
        }
        cache_.clear();
        for (const auto& port : graph_.outputPorts()) observation.outputs.emplace(port.name, text(value(port.value)));
        outputTasks();
        observation.states = project(); observation.effects = effects_;
        return observation;
    }

    std::size_t historyUpdates() const { return historyUpdates_; }

private:
    std::vector<std::string> owner(::wolvrix::lib::core::OperationId op) const {
        return ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, sim::kPartition).value_or(std::vector<std::string>{});
    }
    bool region(::wolvrix::lib::core::OperationId op, std::string_view name) const {
        const auto path = owner(op); return !path.empty() && path[0] == name;
    }
    void execute(::wolvrix::lib::core::OperationId op) {
        const auto kind = graph_.opKind(op);
        if (kind == ::wolvrix::lib::dialect::grhsim::op::dpicCall) call(op);
        else if (kind == ::wolvrix::lib::dialect::grhsim::op::systemTask) task(op);
        else for (const auto result : graph_.opResults(op)) value(result);
    }
    Observation partitionEval() {
        if (schedule_ && !schedule_->stamp.matches(graph_))
            throw std::runtime_error("Oracle received a stale NBA schedule");
        Observation observation;
        for (uint32_t round = 0; round < 64; ++round) {
            cache_.clear(); executed_.clear(); pendingHistory_.clear(); pulses_.clear(); phase_ = "event"; samplingEvents_ = true;
            for (const auto op : graph_.operations()) if (region(op, "event")) execute(op);
            for (const auto& [key, current] : pendingHistory_) { history_[key] = current; ++historyUpdates_; }
            samplingEvents_ = false;
            phase_ = "compute";
            // Execute actual leaf partitions in a dependency/order DAG. This
            // is independent of the optimizer's cutter and does not flatten
            // away the ownership constraints under test.
            std::map<std::vector<std::string>, std::vector<::wolvrix::lib::core::OperationId>> parts;
            std::map<std::vector<std::string>, std::set<std::vector<std::string>>> dependencies;
            std::map<int64_t, ::wolvrix::lib::core::OperationId> effects;
            for (const auto op : graph_.operations()) if (region(op, "compute")) {
                parts[owner(op)].push_back(op);
                if (const auto order = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "grhsim.effectOrder")) effects.emplace(*order, op);
            }
            for (const auto& [part, operations] : parts) for (const auto op : operations)
                for (const auto input : graph_.opOperands(op)) {
                    const auto producer = graph_.valueDef(input);
                    if (producer && parts.contains(owner(producer)) && owner(producer) != part) dependencies[part].insert(owner(producer));
                }
            ::wolvrix::lib::core::OperationId previous;
            for (const auto& [order, op] : effects) {
                if (previous && owner(previous) != owner(op)) dependencies[owner(op)].insert(owner(previous)); previous = op;
            }
            std::set<std::vector<std::string>> done;
            while (done.size() < parts.size()) {
                bool progress = false;
                for (const auto& [part, operations] : parts) {
                    if (done.contains(part) || std::any_of(dependencies[part].begin(), dependencies[part].end(), [&](const auto& dep) { return !done.contains(dep); })) continue;
                    for (const auto op : operations) execute(op);
                    done.insert(part); progress = true;
                }
                if (!progress) throw std::runtime_error("Oracle partition DAG is cyclic");
            }
            observeMonitor();
            auto next = state_;
            std::vector<::wolvrix::lib::core::OperationId> writers;
            for (const auto op : graph_.operations()) if (::wolvrix::lib::dialect::grhsim::isWriter(graph_.opKind(op))) writers.push_back(op);
            std::sort(writers.begin(), writers.end(), [&](auto a, auto b) {
                const auto left = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, a, "writerOrder").value();
                const auto right = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, b, "writerOrder").value();
                return left != right ? left < right : a.index < b.index;
            });
            for (const auto op : writers) {
                for (const auto input : graph_.opOperands(op)) {
                    const auto source = graph_.valueDef(input);
                    if (source && region(source, "compute") && !done.contains(owner(source)))
                        throw std::runtime_error("Missing Compute dependency execution");
                    value(input);
                }
            }
            bool needsNextRound = false;
            for (const auto op : writers) needsNextRound |= write(op, next);
            state_ = std::move(next); phase_ = ""; cache_.clear(); observation.rounds.push_back(project());
            if (!needsNextRound) break;
            if (round == 63) throw std::runtime_error("Partition oracle fixture did not converge");
        }
        phase_ = "output"; cache_.clear();
        for (const auto& port : graph_.outputPorts()) observation.outputs.emplace(port.name, text(value(port.value)));
        outputTasks();
        observation.states = project(); observation.effects = effects_; phase_.clear();
        return observation;
    }
protected:
    using OperationId = ::wolvrix::lib::core::OperationId;
    using ValueId = ::wolvrix::lib::core::ValueId;
    using ValueMap = std::unordered_map<ValueId, SVInt, ::wolvrix::lib::core::ValueIdHash>;

    Observation evalStaged(const std::map<std::string, uint64_t>& inputs) {
        namespace core = ::wolvrix::lib::core;
        namespace dialect = ::wolvrix::lib::dialect::grhsim;
        const auto sample = [&](std::string_view name, ValueId id) {
            const auto found = inputs.find(std::string(name));
            if (found != inputs.end()) inputs_.at(id) = SVInt(graph_.valueWidth(id), found->second, graph_.valueSigned(id));
        };
        for (const auto& port : graph_.inputPorts()) sample(port.name, port.value);
        for (const auto& port : graph_.inoutPorts()) sample(port.name, port.in);
        ++evaluations_; samples_.clear(); effects_.clear(); strobes_.clear();
        std::vector<OperationId> writers, detectors, effects;
        const auto operations = graph_.operations();
        std::unordered_set<OperationId, core::OperationIdHash> visited;
        const auto resolveEffect = [&](auto&& visit, OperationId op) -> void {
            if (!op || !visited.insert(op).second) return;
            auto args = graph_.opOperands(op);
            if (stagedDelayedTask(op)) args = args.first(2);
            for (const auto argument : args) visit(visit, graph_.valueDef(argument));
            if (core::operationEffect(graph_, op) == core::OpEffect::External) effects.push_back(op);
        };
        for (const auto op : operations) {
            const auto kind = graph_.opKind(op);
            if (kind == dialect::op::edgeDetect) detectors.push_back(op);
            if (dialect::isWriter(kind)) writers.push_back(op);
            if (core::operationEffect(graph_, op) == core::OpEffect::External) resolveEffect(resolveEffect, op);
        }
        const auto order = [&](OperationId op) { return core::readAttribute<int64_t>(graph_, op, "writerOrder").value(); };
        std::ranges::sort(writers, [&](auto a, auto b) { return order(a) != order(b) ? order(a) < order(b) : a.index < b.index; });
        Observation observation;
        for (std::size_t round = 0; round < 256; ++round) {
            phase_ = "event";
            cache_.clear(); executed_.clear(); pendingHistory_.clear(); pulses_.clear(); samplingEvents_ = true;
            for (const auto detector : detectors) value(graph_.opResults(detector).front());
            for (const auto& [key, current] : pendingHistory_) { history_[key] = current; ++historyUpdates_; }
            cache_.clear(); samplingEvents_ = false;
            phase_ = "compute";
            for (const auto op : effects) {
                const auto kind = graph_.opKind(op);
                if (kind == dialect::op::systemTask) stagedTask(op, false);
                else if (kind == dialect::op::dpicCall) stagedCall(op, false);
                else for (const auto result : graph_.opResults(op)) value(result);
            }
            auto next = state_;
            bool changed = false;
            for (const auto op : writers) changed |= write(op, next);
            state_ = std::move(next);
            phase_ = "output";
            cache_.clear();
            observation.rounds.push_back(project());
            if (changed) continue;
            for (const auto& port : graph_.outputPorts()) observation.outputs.emplace(port.name, text(value(port.value)));
            for (const auto& port : graph_.inoutPorts()) {
                observation.outputs.emplace(port.name + ".out", text(value(port.out)));
                observation.outputs.emplace(port.name + ".oe", text(value(port.oe)));
            }
            observeMonitor();
            outputTasks();
            observation.states = project();
            observation.effects = effects_;
            return observation;
        }
        throw std::runtime_error("Stage-one graph oracle did not converge");
    }

    static bool zero(const SVInt& bits) { return !bits.hasUnknown() && bits == 0; }
    static SVInt mux(const SVInt& control, const SVInt& yes, const SVInt& no) {
        if (!control.hasUnknown()) return zero(control) ? no : yes;
        if (yes.getBitWidth() != no.getBitWidth())
            throw std::runtime_error("Oracle mux requires equal branch widths");
        // GRH merges each bit, including equal Z lanes. The vendored vector
        // conditional turns equal Z lanes into X when another lane differs.
        std::vector<SVInt> bits;
        bits.reserve(yes.getBitWidth());
        for (auto bit = yes.getBitWidth(); bit-- > 0;) {
            const auto left = yes[bit], right = no[bit];
            bits.emplace_back(exactlyEqual(left, right) ? left : slang::logic_t::x);
        }
        auto result = SVInt::concat(bits);
        result.setSigned(yes.isSigned() && no.isSigned());
        return result;
    }
    static std::string text(const SVInt& bits) { return bits.toString(slang::LiteralBase::Hex, true, bits.getBitWidth()); }
    static SVInt literal(const std::string& input, int32_t width, bool sign) {
        SVInt bits;
        if (input == "x" || input == "'x") bits = SVInt::createFillX(width, sign);
        else if (input == "'0") bits = SVInt(width, 0, sign);
        else if (input == "'1") bits = ~SVInt(width, 0, sign);
        else { bits = SVInt::fromString(input); bits.setSigned(sign); bits = bits.resize(width); }
        return bits;
    }
    SVInt normalize(::wolvrix::lib::core::ValueId id, SVInt bits) const {
        bits.setSigned(graph_.valueSigned(id)); bits = bits.resize(graph_.valueWidth(id)); bits.setSigned(graph_.valueSigned(id));
        // Default fixtures execute the explicitly selected production TwoState
        // policy; frontend tests may observe FourState GRH before conversion.
        if (stagedDesign_ && graph_.valueDomain(id) == ::wolvrix::lib::core::LogicDomain::TwoState) bits.flattenUnknowns();
        if (!preserveUnknowns_) bits.flattenUnknowns();
        return bits;
    }
    SVInt normalizedZero(ValueId id) const { return SVInt(graph_.valueWidth(id), 0, graph_.valueSigned(id)); }
    std::string rawKey(::wolvrix::lib::core::ValueId value) const { return "raw/" + std::to_string(value.index); }
    static bool edge(std::string_view mode, bool previous, bool current) {
        if (mode == "posedge") return !previous && current;
        if (mode == "negedge") return previous && !current;
        if (mode == "both") return previous != current;
        throw std::runtime_error("Unknown oracle edge");
    }
    bool fire(::wolvrix::lib::core::OperationId op) {
        const auto kind = graph_.opKind(op);
        if ((::wolvrix::lib::dialect::grhsim::isWriter(kind) && kind != ::wolvrix::lib::dialect::grhsim::op::latchWritePort) || kind == ::wolvrix::lib::dialect::grhsim::op::dpicCall || kind == ::wolvrix::lib::dialect::grhsim::op::systemTask)
            return !zero(value(graph_.opOperands(op)[0]));
        const auto edges = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge").value_or(std::vector<std::string>{});
        const auto args = graph_.opOperands(op);
        bool active = edges.empty();
        for (std::size_t i = 0; i < edges.size(); ++i) {
            const auto event = args[args.size() - edges.size() + i];
            const auto key = rawKey(event); const bool current = !zero(value(event));
            active |= edge(edges[i], history_[key], current); pendingHistory_[key] = current;
        }
        return active;
    }
    std::map<std::string, std::string> project() {
        std::map<std::string, std::string> result;
        for (const auto& name : probes_) {
            if (const auto state = graph_.findOperation(name); state && state_.contains(state)) result.emplace(name, text(state_.at(state)));
            else if (const auto view = graph_.findValue(name)) result.emplace(name, text(value(view)));
            else throw std::runtime_error("Missing state projection: " + name);
        }
        return result;
    }
    uint64_t random() { random_ ^= random_ << 13; random_ ^= random_ >> 7; random_ ^= random_ << 17; return random_; }
    void log(::wolvrix::lib::core::OperationId op, std::span<const ::wolvrix::lib::core::ValueId> args,
             std::string_view dpiSymbol = {}) {
        std::string entry = dpiSymbol.empty()
            ? std::string(graph_.getOperation(op).symbolText()) + ":"
            : "@dpi " + std::string(dpiSymbol) + ":";
        if (stagedDesign_) {
            for (const auto arg : args) {
                if (graph_.valueType(arg) == ::wolvrix::lib::core::ValueType::String) {
                    const auto format = ::wolvrix::lib::core::readAttribute<std::string>(graph_, graph_.valueDef(arg), "constValue").value();
                    entry += std::to_string(format.size()) + "'s" + format + ",";
                } else {
                    entry += text(value(arg)) + ",";
                }
            }
            effects_.push_back(std::move(entry));
            return;
        }
        for (const auto arg : args) entry += text(value(arg)) + ",";
        effects_.push_back(std::move(entry));
    }
    std::span<const ::wolvrix::lib::core::ValueId> taskArguments(::wolvrix::lib::core::OperationId op) const {
        const auto first = graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::systemTask ? 2u : 1u;
        const auto args = graph_.opOperands(op);
        const auto events = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge")
            .value_or(std::vector<std::string>{}).size();
        return args.subspan(first, args.size() - first - events);
    }
    bool updateTaskValues(std::vector<SVInt>& previous, std::span<const ::wolvrix::lib::core::ValueId> args) {
        std::vector<SVInt> current;
        current.reserve(args.size());
        for (const auto arg : args) current.push_back(value(arg));
        const bool changed = !std::equal(current.begin(), current.end(), previous.begin(), previous.end(),
            [](const SVInt& a, const SVInt& b) { return exactlyEqual(a, b); });
        previous = std::move(current);
        return changed;
    }
    void observeMonitor() {
        if (monitorSite_ && updateTaskValues(monitorValues_, taskArguments(monitorSite_)))
            monitorPending_ = true;
    }
    void outputTasks() {
        if (monitorPending_) log(monitorSite_, taskArguments(monitorSite_));
        for (const auto op : strobes_) log(op, taskArguments(op));
        monitorPending_ = false;
    }
    bool strobeName(std::string_view name) const { return name == "strobe" || (stagedDesign_ && name == "fstrobe"); }
    bool monitorName(std::string_view name) const { return name == "monitor" || (stagedDesign_ && name == "fmonitor"); }
    bool stagedDelayedTask(OperationId op) const {
        if (graph_.opKind(op) != ::wolvrix::lib::dialect::grhsim::op::systemTask) return false;
        auto name = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "name").value();
        if (name.starts_with('$')) name.erase(0, 1);
        return strobeName(name) || monitorName(name);
    }
    bool stagedTask(OperationId op, bool scheduled, std::optional<int>* exitStatus = nullptr) {
        const auto args = graph_.opOperands(op);
        auto name = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "name").value();
        if (name.starts_with('$')) name.erase(0, 1);
        const bool initial = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "procKind") == "initial";
        if (initial && initialTasks_.contains(op)) return false;
        const bool eventDriven = ::wolvrix::lib::core::readAttribute<bool>(graph_, op, "eventDriven").value_or(false);
        const bool deferred = strobeName(name) || monitorName(name);
        if (!initial && !eventDriven && !scheduled) {
            const auto [slot, inserted] = taskPrevious_.try_emplace(op);
            if (!updateTaskValues(slot->second, deferred ? args.subspan(1, 1) : args.subspan(1)) && !inserted)
                return false;
        }
        if (!fire(op) || !enabled(value(args[1]))) return false;
        if (initial) initialTasks_.insert(op);
        if (exitStatus && (name == "finish" || name == "stop" || name == "fatal")) {
            const auto arguments = taskArguments(op);
            *exitStatus = arguments.empty() || graph_.valueType(arguments.front()) != ::wolvrix::lib::core::ValueType::Logic
                ? (name == "fatal" ? 1 : 0)
                : static_cast<int>(value(arguments.front()).as<std::uint32_t>().value());
            if (name != "finish" && name != "stop" && arguments.size() > 1) log(op, arguments.subspan(1));
            return true;
        }
        if (strobeName(name)) strobes_.push_back(op);
        else if (monitorName(name)) {
            monitorSite_ = op;
            monitorPending_ = true;
        } else log(op, taskArguments(op));
        return true;
    }
    void task(::wolvrix::lib::core::OperationId op) {
        const auto kind = graph_.opKind(op); const auto args = graph_.opOperands(op);
        const auto first = kind == ::wolvrix::lib::dialect::grhsim::op::systemTask ? 2u : 1u;
        const auto name = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "name").value();
        const auto process = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "procKind");
        const bool initial = process == "initial";
        if (initial && initialTasks_.contains(op)) return;
        const bool eventDriven = ::wolvrix::lib::core::readAttribute<bool>(graph_, op, "eventDriven").value_or(false) ||
            !::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge")
                .value_or(std::vector<std::string>{}).empty();
        const auto displayArgs = taskArguments(op);
        const auto condition = args[first - 1];
        if (!initial && !eventDriven) {
            const auto [slot, inserted] = taskPrevious_.try_emplace(op);
            if (!updateTaskValues(slot->second, args.subspan(first - 1, displayArgs.size() + 1)) && !inserted)
                return;
        }
        if (!fire(op) || zero(value(condition))) return;
        if (initial) initialTasks_.insert(op);
        if (name == "strobe") strobes_.push_back(op);
        else if (name == "monitor") {
            monitorSite_ = op;
            monitorPending_ = true;
            updateTaskValues(monitorValues_, displayArgs);
        } else log(op, displayArgs);
    }
    bool stagedCall(OperationId op, bool scheduled) {
        if (phase_ == "compute" && !executed_.contains(op)) {
            const auto args = graph_.opOperands(op);
            if (!scheduled && !::wolvrix::lib::core::readAttribute<bool>(graph_, op, "eventDriven").value_or(false)) {
                const auto [slot, inserted] = callPrevious_.try_emplace(op);
                if (!updateTaskValues(slot->second, args.subspan(1)) && !inserted) executed_.insert(op);
            }
            if (!enabled(value(args[1]))) executed_.insert(op);
        }
        const auto before = effects_.size();
        call(op);
        return effects_.size() != before;
    }
    void call(::wolvrix::lib::core::OperationId op) {
        const auto args = graph_.opOperands(op), results = graph_.opResults(op);
        const auto first = graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::dpicCall ? 2u : 1u;
        auto& held = held_[op];
        if (held.empty()) for (const auto result : results) held.emplace_back(graph_.valueWidth(result), 0, graph_.valueSigned(result));
        if (!phase_.empty() && phase_ != "compute") {
            for (std::size_t i = 0; i < results.size(); ++i) cache_.insert_or_assign(results[i], held[i]);
            return;
        }
        if (executed_.insert(op).second && fire(op) && !zero(value(args[first - 1]))) {
            const auto events = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge").value_or(std::vector<std::string>{}).size();
            const auto inputs = args.subspan(first, args.size() - first - events);
            if (dpiCallback_) {
                const auto symbol = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "targetImportSymbol").value();
                log(op, inputs, symbol);
                std::vector<SVInt> arguments;
                for (const auto argument : inputs) arguments.push_back(value(argument));
                auto returned = dpiCallback_(symbol, arguments);
                if (returned.size() != results.size())
                    throw std::invalid_argument("Test DPI result count differs from the import");
                for (std::size_t i = 0; i < results.size(); ++i) held[i] = normalize(results[i], std::move(returned[i]));
            } else {
                log(op, inputs);
                uint64_t hash = 17;
                for (std::size_t i = first; i < args.size() - events; ++i)
                    hash = hash * 131 + value(args[i]).getRawPtr()[0];
                for (std::size_t i = 0; i < results.size(); ++i)
                    held[i] = normalize(results[i], SVInt(64, hash + i, false));
            }
        }
        for (std::size_t i = 0; i < results.size(); ++i) cache_.insert_or_assign(results[i], held[i]);
    }
    static bool enabled(const SVInt& bits) { return static_cast<bool>(bits[0]); }

    void evaluateFixedPoint(OperationId op) {
        const auto name = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "bodyGraph").value();
        const auto* graph = stagedDesign_ ? stagedDesign_->findGraph(name) : nullptr;
        if (!graph) throw std::runtime_error("Missing oracle fixed-point body: " + name);
        Oracle body(*graph, {}, nullptr, preserveUnknowns_, stagedDesign_, fixedPointLimit_);
        body.strictOperands_ = true;
        body.checkArrayReadAxes_ = checkArrayReadAxes_;
        const auto inputs = graph->inputPorts();
        const auto operands = graph_.opOperands(op);
        for (std::size_t i = 0; i < inputs.size(); ++i) body.inputs_.at(inputs[i].value) = value(operands[i]);
        auto& previous = fixedPointValues_[op];
        const auto operations = graph->operations();
        if (previous.empty())
            for (const auto member : operations)
                for (const auto result : graph->opResults(member)) previous.emplace(result, body.normalizedZero(result));
        body.cache_ = previous;
        for (std::size_t i = 0; i < fixedPointLimit_; ++i) {
            bool changed = false;
            for (const auto member : operations) {
                for (const auto result : graph->opResults(member)) {
                    const auto before = body.cache_.at(result);
                    changed |= !exactlyEqual(before, body.evaluateResult(result));
                }
            }
            if (changed) continue;
            previous = std::move(body.cache_);
            body.cache_ = previous;
            const auto outputs = graph->outputPorts();
            const auto results = graph_.opResults(op);
            for (std::size_t slot = 0; slot < outputs.size(); ++slot)
                cache_.insert_or_assign(results[slot], body.value(outputs[slot].value));
            return;
        }
        throw std::runtime_error("Oracle fixed-point unit did not converge: " + graph_.operationDisplayName(op) + " (" + name + ")");
    }

    SVInt evaluateResult(ValueId id) {
        // A self-read in a fixed-point body reads the previous result while
        // the explicitly requested result is being evaluated.
        previousResult_ = cache_.extract(id);
        eagerResult_ = id;
        auto current = value(id);
        previousResult_ = {};
        return current;
    }

    SVInt value(::wolvrix::lib::core::ValueId id) {
        const bool refresh = eagerResult_ && std::exchange(eagerResult_, {}) == id;
        if (!refresh && previousResult_ && previousResult_.key() == id) return previousResult_.mapped();
        if (const auto found = cache_.find(id); found != cache_.end()) return found->second;
        if (const auto found = inputs_.find(id); found != inputs_.end()) return found->second;
        const auto op = graph_.valueDef(id);
        if (strictOperands_ && !refresh)
            throw std::runtime_error("Oracle read an unpublished value: " + graph_.valueDisplayName(id));
        if (!op) return SVInt(graph_.valueWidth(id), 0, graph_.valueSigned(id));
        const auto kind = graph_.opKind(op);
        const auto args = graph_.opOperands(op);
        const auto a = [&](std::size_t i) { return value(args[i]); };
        SVInt result;
        if (kind == ::wolvrix::lib::transform::simplify::fixedPoint && stagedDesign_) {
            evaluateFixedPoint(op);
            return cache_.at(id);
        }
        if (kind == ::wolvrix::lib::dialect::grhsim::op::dpicCall && stagedDesign_) {
            stagedCall(op, false);
            return cache_.at(id);
        }
        if (stagedDesign_) {
            namespace grh = ::wolvrix::lib::dialect::grh;
            if (kind == grh::op::constant && graph_.valueType(id) == ::wolvrix::lib::core::ValueType::String) {
                // String display literals are immutable. Their format is logged
                // directly, while this marker participates in activity checking.
                return cache_.insert_or_assign(id, normalizedZero(id)).first->second;
            }
            if (kind == grh::op::caseEq || kind == grh::op::caseNe) {
                const bool same = exactlyEqual(a(0), a(1));
                return cache_.insert_or_assign(id, normalize(id, SVInt(1, kind == grh::op::caseEq ? same : !same, false))).first->second;
            }
        }
        if (kind == ::wolvrix::lib::dialect::grh::op::constant) result = literal(::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "constValue").value(), graph_.valueWidth(id), graph_.valueSigned(id));
        else if (kind == ::wolvrix::lib::dialect::grh::op::registerReadPort || kind == ::wolvrix::lib::dialect::grh::op::latchReadPort || kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) {
            const auto target = graph_.findOperation(::wolvrix::lib::core::readAttribute<std::string>(graph_, op, kind == ::wolvrix::lib::dialect::grh::op::latchReadPort ? "latchSymbol" : "regSymbol").value());
            result = state_.at(target);
            if (kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) {
                const auto type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph_, target); int64_t offset = 0, stride = type.width; bool valid = true;
                for (std::size_t i = 0; i < args.size(); ++i) {
                    const auto index = a(i).as<uint64_t>();
                    if (!index || *index >= static_cast<uint64_t>(type.shape[i])) { valid = false; break; }
                    stride /= type.shape[i]; offset += *index * stride;
                }
                result = valid ? result.lshr(SVInt(static_cast<uint64_t>(offset))) : SVInt(graph_.valueWidth(id), 0, false);
            }
        } else if (kind == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) {
            if (!samplingEvents_ && pulses_.contains(id)) return pulses_.at(id);
            if (stagedDesign_) {
                const auto key = "edge/" + std::to_string(op.index);
                const bool current = enabled(a(0));
                const auto mode = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "edge").value();
                const SVInt pulse(1, edge(mode, history_[key], current), false);
                pendingHistory_[key] = current;
                pulses_.insert_or_assign(id, pulse);
                cache_.insert_or_assign(id, pulse);
                return pulse;
            }
            const auto key = "edge/" + std::to_string(op.index); const bool current = !zero(a(0));
            result = SVInt(1, edge(::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "edge").value(), history_[key], current), false);
            pendingHistory_[key] = current;
            pulses_.insert_or_assign(id, result);
        } else if (kind == ::wolvrix::lib::dialect::grh::op::dpicCall || kind == ::wolvrix::lib::dialect::grhsim::op::dpicCall) { call(op); return cache_.at(id); }
        else if (kind == ::wolvrix::lib::dialect::grh::op::systemFunction || kind == ::wolvrix::lib::dialect::grhsim::op::systemFunction) {
            const auto name = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "name").value();
            const bool pure = ::wolvrix::lib::dialect::grh::systemFunctionEffect(graph_, op) == "pure";
            const auto sample = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "sampleId").value_or("grhsim.sample/" + std::string(graph_.getOperation(op).symbolText()));
            if (!pure && !phase_.empty() && phase_ != "compute") {
                if (samples_.contains(sample)) return normalize(id, samples_.at(sample));
                if (heldSamples_.contains(sample)) return normalize(id, heldSamples_.at(sample));
                return SVInt(graph_.valueWidth(id), 0, graph_.valueSigned(id));
            }
            if (!pure && samples_.contains(sample)) return normalize(id, samples_.at(sample));
            if (name == "clog2") result = SVInt(static_cast<uint64_t>(slang::clog2(a(0))));
            else if (name == "random" || name == "urandom") result = SVInt(64, random(), false);
            else if (name == "time") result = SVInt(64, evaluations_, false);
            else throw std::runtime_error("Unsupported oracle system function: " + name);
            if (!pure) { samples_.emplace(sample, normalize(id, result)); heldSamples_.insert_or_assign(sample, normalize(id, result)); log(op, args); }
        } else if (kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) {
            // Interpret the normative leaf-wise mux directly, without the
            // production CombArrayUpdate accessor/evaluator or packed-shift route.
            result = a(0);
            const auto shape = graph_.valueShape(args[0]);
            const auto width = graph_.valueLogicalType(args[0]).leafWidth();
            const auto leaves = graph_.valueWidth(args[0]) / width;
            const auto counts = ::wolvrix::lib::core::readAttribute<std::vector<int64_t>>(graph_, op, "indexCounts").value();
            std::size_t operand = 1;
            for (const auto rank : counts) {
                const auto enable = a(operand);
                std::vector<SVInt> indices;
                for (int64_t axis = 0; axis < rank; ++axis) indices.push_back(a(operand + 1 + axis));
                const auto payload = a(operand + 1 + rank);
                int64_t suffix = leaves;
                for (int64_t axis = 0; axis < rank; ++axis) suffix /= shape[axis];
                for (int64_t leaf = 0; leaf < leaves; ++leaf) {
                    auto match = enable;
                    int64_t stride = leaves;
                    for (int64_t axis = 0; axis < rank; ++axis) {
                        stride /= shape[axis];
                        const auto coordinate = static_cast<uint64_t>((leaf / stride) % shape[axis]);
                        auto index = indices[axis];
                        index.setSigned(false);
                        const auto compareWidth = std::max<uint32_t>(index.getBitWidth(), 64u);
                        match &= SVInt(index.resize(compareWidth) == SVInt(compareWidth, coordinate, false));
                    }
                    const auto low = leaf * width;
                    const auto source = (leaf % suffix) * width;
                    const auto high = low + width - 1;
                    const auto selected = mux(match, payload.slice(source + width - 1, source),
                                              result.slice(high, low));
                    // Vendored SVInt::set loses prior known bytes when this
                    // first replacement introduces X/Z. Assemble slices so
                    // unrelated known lanes remain independent oracle data.
                    std::vector<SVInt> pieces;
                    if (high + 1 < result.getBitWidth()) pieces.push_back(result.slice(result.getBitWidth() - 1, high + 1));
                    pieces.push_back(selected);
                    if (low) pieces.push_back(result.slice(low - 1, 0));
                    result = SVInt::concat(pieces);
                }
                operand += static_cast<std::size_t>(rank) + 2;
            }
        } else if (kind == ::wolvrix::lib::dialect::grh::op::assign) result = a(0);
        else if (kind == ::wolvrix::lib::dialect::grh::op::add) result = a(0) + a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::sub) result = a(0) - a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::mul) result = a(0) * a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::div) result = a(0) / a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::mod) result = a(0) % a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::bitAnd) result = a(0) & a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::bitOr) result = a(0) | a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::bitXor) result = a(0) ^ a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::bitXnor) result = ~(a(0) ^ a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::bitNot) result = ~a(0);
        else if (kind == ::wolvrix::lib::dialect::grh::op::logicNot) result = SVInt(!a(0));
        else if (kind == ::wolvrix::lib::dialect::grh::op::logicAnd) result = SVInt(a(0) && a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::logicOr) result = SVInt(a(0) || a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::eq || kind == ::wolvrix::lib::dialect::grh::op::caseEq) result = SVInt(a(0) == a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::ne || kind == ::wolvrix::lib::dialect::grh::op::caseNe) result = SVInt(a(0) != a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::lt) result = SVInt(a(0) < a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::le) result = SVInt(a(0) <= a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::gt) result = SVInt(a(0) > a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::ge) result = SVInt(a(0) >= a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::shl) result = a(0).shl(a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::lShr) result = a(0).lshr(a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::aShr) result = a(0).ashr(a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::reduceAnd) result = SVInt(a(0).reductionAnd());
        else if (kind == ::wolvrix::lib::dialect::grh::op::reduceOr) result = SVInt(a(0).reductionOr());
        else if (kind == ::wolvrix::lib::dialect::grh::op::reduceXor) result = SVInt(a(0).reductionXor());
        else if (kind == ::wolvrix::lib::dialect::grh::op::mux) result = preserveUnknowns_ ?
            mux(a(0), a(1), a(2)) : zero(a(0)) ? a(2) : a(1);
        else if (kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::arrayCreate) {
            std::vector<SVInt> parts;
            for (std::size_t i = 0; i < args.size(); ++i) parts.push_back(a(kind == ::wolvrix::lib::dialect::grh::op::concat ? i : args.size() - i - 1));
            result = SVInt::concat(parts);
        } else if (kind == ::wolvrix::lib::dialect::grh::op::replicate) result = a(0).replicate(SVInt(static_cast<uint64_t>(::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "rep").value())));
        else if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic) result = a(0).slice(::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "sliceEnd").value(), ::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "sliceStart").value());
        else if (kind == ::wolvrix::lib::dialect::grh::op::sliceDynamic) result = a(0).lshr(a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray) {
            uint64_t row = 0;
            const auto shape = graph_.valueShape(args[0]);
            bool valid = true;
            for (std::size_t i = 1; i < args.size(); ++i) {
                auto bits = a(i);
                // grh.sliceArray coordinates are unsigned in every stage.
                bits.setSigned(false);
                const auto index = bits.as<uint64_t>();
                if (checkArrayReadAxes_ && (!index || *index >= static_cast<uint64_t>(shape[i - 1]))) {
                    valid = false;
                    break;
                }
                row = row * shape[i - 1] + index.value();
            }
            result = valid ? a(0).lshr(SVInt(row * graph_.valueWidth(id))) : normalizedZero(id);
        } else throw std::runtime_error("Unsupported oracle op: " + std::string(::wolvrix::lib::core::toString(kind)));
        result = normalize(id, result); cache_.insert_or_assign(id, result); return result;
    }
    bool write(::wolvrix::lib::core::OperationId op, std::unordered_map<::wolvrix::lib::core::OperationId, SVInt, ::wolvrix::lib::core::OperationIdHash>& next,
               bool compareArrayWrites = false) {
        const auto kind = graph_.opKind(op);
        const auto args = graph_.opOperands(op);
        const bool converted = ::wolvrix::lib::dialect::grhsim::isWriter(kind), latch = kind == ::wolvrix::lib::dialect::grhsim::op::latchWritePort || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
        const auto first = converted && !latch ? 1u : 0u;
        if (!fire(op) || zero(value(args[first]))) return false;
        if (stagedDesign_ && !enabled(value(args[first]))) return false;
        const auto target = graph_.findOperation(::wolvrix::lib::core::readAttribute<std::string>(graph_, op, latch ? "latchSymbol" : "regSymbol").value());
        const auto type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph_, target);
        const bool indexed = kind == ::wolvrix::lib::dialect::grhsim::op::registerWriteArrayPort || kind == ::wolvrix::lib::dialect::grhsim::op::registerWriteArrayMaskPort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
        const bool masked = latch || kind == ::wolvrix::lib::dialect::grhsim::op::registerWriteMaskPort || kind == ::wolvrix::lib::dialect::grhsim::op::registerWriteArrayMaskPort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
        const bool fill = kind == ::wolvrix::lib::dialect::grhsim::op::registerFillPort || kind == ::wolvrix::lib::dialect::grh::op::registerFillPort;
        const auto events = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge").value_or(std::vector<std::string>{}).size();
        const auto end = args.size() - events, dataIndex = end - (masked ? 2 : 1);
        int64_t offset = 0, width = type.width;
        if (indexed) {
            const auto rank = dataIndex - first - 1;
            for (std::size_t i = 0; i < rank; ++i) {
                const auto index = value(args[first + 1 + i]).as<uint64_t>();
                if (!index || *index >= static_cast<uint64_t>(type.shape[i])) return false;
                width /= type.shape[i]; offset += *index * width;
            }
        }
        auto data = value(args[dataIndex]);
        if (fill && data.getBitWidth() == static_cast<unsigned>(type.leafWidth()))
            data = data.replicate(SVInt(static_cast<uint64_t>(type.width / type.leafWidth())));
        data = data.resize(width);
        auto& targetValue = next.at(target);
        const bool compare = type.shape.empty() || compareArrayWrites;
        const auto before = compare ? targetValue.slice(offset + width - 1, offset) : SVInt{};
        if (stagedDesign_ && masked && !enabled(SVInt(value(args[end - 1]).resize(width).reductionOr()))) return false;
        if (!masked) targetValue.set(offset + width - 1, offset, data);
        else {
            // GRH mask writes use procedural if(mask[i]): zero or unknown
            // mask lanes hold their exact old value, including Z.
            const auto mask = value(args[end - 1]).resize(width);
            for (int32_t bit = 0; bit < width; ++bit)
                if (static_cast<bool>(mask[bit]))
                    targetValue.set(offset + bit, offset + bit, data.slice(bit, bit));
        }
        return !compare || !exactlyEqual(before, targetValue.slice(offset + width - 1, offset));
    }

    const ::wolvrix::lib::core::Graph& graph_;
    std::vector<std::string> probes_;
    std::unordered_map<::wolvrix::lib::core::OperationId, SVInt, ::wolvrix::lib::core::OperationIdHash> state_;
    std::unordered_map<::wolvrix::lib::core::ValueId, SVInt, ::wolvrix::lib::core::ValueIdHash> inputs_, cache_;
    std::unordered_map<::wolvrix::lib::core::ValueId, SVInt, ::wolvrix::lib::core::ValueIdHash> pulses_;
    std::unordered_map<::wolvrix::lib::core::OperationId, std::vector<SVInt>, ::wolvrix::lib::core::OperationIdHash> held_;
    std::unordered_map<::wolvrix::lib::core::OperationId, std::vector<SVInt>, ::wolvrix::lib::core::OperationIdHash> taskPrevious_;
    std::unordered_map<OperationId, std::vector<SVInt>, ::wolvrix::lib::core::OperationIdHash> callPrevious_;
    std::map<std::string, bool> history_, pendingHistory_;
    std::map<std::string, SVInt> samples_;
    std::map<std::string, SVInt> heldSamples_;
    const sim::NbaSchedule* schedule_ = nullptr;
    bool preserveUnknowns_ = false;
    const ::wolvrix::lib::core::Design* stagedDesign_ = nullptr;
    std::size_t fixedPointLimit_ = 256;
    DpiCallback dpiCallback_;
    bool strictOperands_ = false;
    bool checkArrayReadAxes_ = false;
    ValueId eagerResult_{};
    ValueMap::node_type previousResult_;
    std::unordered_map<OperationId, ValueMap, ::wolvrix::lib::core::OperationIdHash> fixedPointValues_;
    std::string phase_;
    bool samplingEvents_ = false;
    ::wolvrix::lib::core::OperationId monitorSite_;
    std::vector<SVInt> monitorValues_;
    bool monitorPending_ = false;
    std::vector<::wolvrix::lib::core::OperationId> strobes_;
    std::unordered_set<::wolvrix::lib::core::OperationId, ::wolvrix::lib::core::OperationIdHash> initialTasks_;
    std::unordered_set<::wolvrix::lib::core::OperationId, ::wolvrix::lib::core::OperationIdHash> executed_;
    std::vector<std::string> effects_;
    uint64_t random_ = 417, evaluations_ = 0;
    std::size_t historyUpdates_ = 0;
};
} // namespace grhsim_test
#endif
