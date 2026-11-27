#ifndef WOLVRIX_TEST_GRHSIM_ORACLE_HPP
#define WOLVRIX_TEST_GRHSIM_ORACLE_HPP

// Test-only logical observations. No emitter layout, optimizer evaluator or
// SessionStore artifact is used by the unpartitioned reference. The candidate
// interpreter separately consumes ownership and the published sink schedule.
#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim/sink-schedule.hpp"
#include "transform/grhsim/validation.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <fstream>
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
    explicit Oracle(const ::wolvrix::lib::core::Graph& graph, std::vector<std::string> probes = {}, const sim::SinkSchedule* schedule = nullptr,
                    bool preserveUnknowns = false)
        : graph_(graph), probes_(std::move(probes)), schedule_(schedule), preserveUnknowns_(preserveUnknowns) { init(); }

    void init() {
        state_.clear(); history_.clear(); pendingHistory_.clear(); held_.clear(); samples_.clear();
        inputs_.clear(); cache_.clear(); effects_.clear(); random_ = 417; evaluations_ = 0; historyUpdates_ = 0;
        taskPrevious_.clear(); heldSamples_.clear(); pulses_.clear(); phase_.clear(); samplingEvents_ = false;
        for (const auto& port : graph_.inputPorts()) inputs_.emplace(port.value, SVInt(graph_.valueWidth(port.value), 0, graph_.valueSigned(port.value)));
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
            if (!preserveUnknowns_) bits.flattenUnknowns();
            state_.emplace(op, bits);
        }
        // All fixture event cones use the legacy statically evaluable subset.
        for (const auto op : graph_.operations()) {
            if (graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect)
                history_["edge/" + std::to_string(op.index)] = !zero(literal(::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "prevInit").value(), 1, false));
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
        for (const auto& port : graph_.inputPorts()) {
            const auto found = inputs.find(port.name);
            if (found != inputs.end()) inputs_[port.value] = SVInt(graph_.valueWidth(port.value), found->second, graph_.valueSigned(port.value));
        }
        ++evaluations_; samples_.clear(); effects_.clear(); deferred_.clear();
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
                if (kind == ::wolvrix::lib::dialect::grh::op::dpicCall || kind == ::wolvrix::lib::dialect::grhsim::op::dpiCall) call(op);
                if (kind == ::wolvrix::lib::dialect::grh::op::systemTask || kind == ::wolvrix::lib::dialect::grhsim::op::systemTask) task(op);
            }
            auto next = state_;
            std::vector<::wolvrix::lib::core::OperationId> writers;
            for (const auto op : graph_.operations())
                if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind(op)) || graph_.opKind(op) == ::wolvrix::lib::dialect::grh::op::latchWritePort || ::wolvrix::lib::dialect::grhsim::isWriter(graph_.opKind(op))) writers.push_back(op);
            std::sort(writers.begin(), writers.end(), [&](auto a, auto b) {
                const auto left = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, a, "writerOrder").value();
                const auto right = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, b, "writerOrder").value();
                return left != right ? left < right : a.index < b.index;
            });
            for (const auto op : writers) write(op, next);
            // Every detector samples history once, even when all consumers are disabled.
            for (const auto op : graph_.operations())
                if (graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) value(graph_.opResults(op)[0]);
            for (const auto& [key, current] : pendingHistory_) { history_[key] = current; ++historyUpdates_; }
            samplingEvents_ = false;
            const bool changed = std::any_of(next.begin(), next.end(), [&](const auto& entry) {
                return !exactlyEqual(entry.second, state_.at(entry.first));
            });
            state_ = std::move(next); cache_.clear();
            observation.rounds.push_back(project());
            if (!changed) break;
            if (round == 63) throw std::runtime_error("Oracle fixture did not converge");
        }
        cache_.clear();
        for (const auto& port : graph_.outputPorts()) observation.outputs.emplace(port.name, text(value(port.value)));
        for (const auto op : graph_.operations()) {
            const auto kind = graph_.opKind(op);
            if (kind != ::wolvrix::lib::dialect::grh::op::systemTask && kind != ::wolvrix::lib::dialect::grhsim::op::systemTask) continue;
            const auto name = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "name").value();
            if (name != "monitor" && name != "strobe") continue;
            const auto args = graph_.opOperands(op);
            const auto first = kind == ::wolvrix::lib::dialect::grhsim::op::systemTask ? 2u : 1u;
            const auto events = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge").value_or(std::vector<std::string>{}).size();
            const bool event = events || ::wolvrix::lib::core::readAttribute<bool>(graph_, op, "eventDriven").value_or(false);
            bool changed = false;
            if (!event) {
                auto& previous = taskPrevious_[op];
                if (previous.empty()) for (std::size_t i = first - 1; i < args.size(); ++i) previous.emplace_back(graph_.valueWidth(args[i]), 0, false);
                for (std::size_t i = first - 1; i < args.size(); ++i) {
                    const auto current = value(args[i]); changed |= !exactlyEqual(current, previous[i - first + 1]); previous[i - first + 1] = current;
                }
            }
            if ((event ? deferred_.contains(op) : changed) && !zero(value(args[first - 1])))
                log(op, args.subspan(first, args.size() - first - events));
        }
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
        if (kind == ::wolvrix::lib::dialect::grhsim::op::dpiCall) call(op);
        else if (kind == ::wolvrix::lib::dialect::grhsim::op::systemTask) task(op);
        else for (const auto result : graph_.opResults(op)) value(result);
    }
    Observation partitionEval() {
        if (schedule_ && !sim::verifySinkSchedule(graph_, *schedule_).empty()) throw std::runtime_error("Oracle received an invalid schedule");
        Observation observation;
        for (uint32_t round = 0; round < 64; ++round) {
            cache_.clear(); executed_.clear(); pendingHistory_.clear(); pulses_.clear(); phase_ = "event"; samplingEvents_ = true;
            for (const auto op : graph_.operations()) if (region(op, "event")) execute(op);
            for (const auto& [key, current] : pendingHistory_) { history_[key] = current; ++historyUpdates_; }
            samplingEvents_ = false;
            for (const auto op : graph_.operations())
                if (::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "grhsim.timeslot") == "event" && fire(op)) deferred_.insert(op);
            phase_ = "general";
            // Execute actual leaf partitions in a dependency/order DAG. This
            // is independent of the optimizer's cutter and does not flatten
            // away the ownership constraints under test.
            std::map<std::vector<std::string>, std::vector<::wolvrix::lib::core::OperationId>> parts;
            std::map<std::vector<std::string>, std::set<std::vector<std::string>>> dependencies;
            std::map<int64_t, ::wolvrix::lib::core::OperationId> effects;
            for (const auto op : graph_.operations()) if (region(op, "general") && !::wolvrix::lib::dialect::grhsim::isWriter(graph_.opKind(op))) {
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
            const auto before = state_;
            auto next = state_;
            std::vector<::wolvrix::lib::core::OperationId> writers;
            if (schedule_) for (const auto& run : schedule_->generalRuns) {
                for (const auto ordinal : sim::requiredNonsinkOrdinals(*schedule_, run))
                    if (!done.contains(schedule_->nonsinkKeys[ordinal])) throw std::runtime_error("Missing sink dependency execution");
                writers.insert(writers.end(), run.orderedWriters.begin(), run.orderedWriters.end());
            } else {
                for (const auto op : graph_.operations()) if (::wolvrix::lib::dialect::grhsim::isWriter(graph_.opKind(op))) writers.push_back(op);
                std::sort(writers.begin(), writers.end(), [&](auto a, auto b) {
                    const auto left = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, a, "writerOrder").value();
                    const auto right = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, b, "writerOrder").value();
                    return left != right ? left < right : a.index < b.index;
                });
            }
            for (const auto op : writers) for (const auto input : graph_.opOperands(op)) value(input); // General snapshots.
            for (const auto op : writers) {
                const auto target = ::wolvrix::lib::dialect::grhsim::writerTarget(graph_, op);
                if (::wolvrix::lib::core::readAttribute<std::string>(graph_, target, "grhsim.statePolicy") != "large-sink") write(op, next);
            }
            phase_ = "large";
            if (schedule_) {
                for (const auto& run : schedule_->largeCommitRuns) for (const auto op : run.orderedWriters) write(op, next);
            } else for (const auto op : writers)
                if (::wolvrix::lib::core::readAttribute<std::string>(graph_, ::wolvrix::lib::dialect::grhsim::writerTarget(graph_, op), "grhsim.statePolicy") == "large-sink") write(op, next);
            state_ = std::move(next); phase_ = ""; cache_.clear(); observation.rounds.push_back(project());
            if (state_ == before) break;
            if (round == 63) throw std::runtime_error("Partition oracle fixture did not converge");
        }
        phase_ = "output"; cache_.clear();
        for (const auto& port : graph_.outputPorts()) observation.outputs.emplace(port.name, text(value(port.value)));
        // All task comparisons observe old histories; commit every new history
        // together only after every Output task has evaluated.
        for (const auto op : graph_.operations()) if (region(op, "output") && graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::systemTask) {
            const auto args = graph_.opOperands(op);
            if ((::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "grhsim.timeslot") != "event" || deferred_.contains(op)) && !zero(value(args[1]))) log(op, args.subspan(2));
        }
        std::vector<std::pair<::wolvrix::lib::core::OperationId, SVInt>> histories;
        for (const auto op : graph_.operations()) if (graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::historyWrite)
            histories.emplace_back(::wolvrix::lib::dialect::grhsim::writerTarget(graph_, op), value(graph_.opOperands(op)[0]));
        for (const auto& [state, bits] : histories) state_.at(state) = bits;
        observation.states = project(); observation.effects = effects_; phase_.clear();
        return observation;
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
        else if (input == "'1") bits = ~SVInt(width, 0, sign);
        else { bits = SVInt::fromString(input); bits.setSigned(sign); bits = bits.resize(width); }
        return bits;
    }
    SVInt normalize(::wolvrix::lib::core::ValueId id, SVInt bits) const {
        bits.setSigned(graph_.valueSigned(id)); bits = bits.resize(graph_.valueWidth(id)); bits.setSigned(graph_.valueSigned(id));
        // Default fixtures execute the explicitly selected production TwoState
        // policy; frontend tests may observe FourState GRH before conversion.
        if (!preserveUnknowns_) bits.flattenUnknowns();
        return bits;
    }
    std::string rawKey(::wolvrix::lib::core::ValueId value) const { return "raw/" + std::to_string(value.index); }
    static bool edge(std::string_view mode, bool previous, bool current) {
        if (mode == "posedge") return !previous && current;
        if (mode == "negedge") return previous && !current;
        if (mode == "both") return previous != current;
        throw std::runtime_error("Unknown oracle edge");
    }
    bool fire(::wolvrix::lib::core::OperationId op) {
        const auto kind = graph_.opKind(op);
        if ((::wolvrix::lib::dialect::grhsim::isWriter(kind) && kind != ::wolvrix::lib::dialect::grhsim::op::latchWrite) || kind == ::wolvrix::lib::dialect::grhsim::op::dpiCall || kind == ::wolvrix::lib::dialect::grhsim::op::systemTask)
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
    void log(::wolvrix::lib::core::OperationId op, std::span<const ::wolvrix::lib::core::ValueId> args) {
        std::string entry = std::string(graph_.getOperation(op).symbolText()) + ":";
        for (const auto arg : args) entry += text(value(arg)) + ",";
        effects_.push_back(std::move(entry));
    }
    void task(::wolvrix::lib::core::OperationId op) {
        const auto kind = graph_.opKind(op); const auto args = graph_.opOperands(op);
        const auto first = kind == ::wolvrix::lib::dialect::grhsim::op::systemTask ? 2u : 1u;
        const auto name = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "name").value();
        if (name == "monitor" || name == "strobe") { if (fire(op)) deferred_.insert(op); return; }
        if (!fire(op) || zero(value(args[first - 1]))) return;
        const auto events = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge").value_or(std::vector<std::string>{}).size();
        log(op, args.subspan(first, args.size() - first - events));
    }
    void call(::wolvrix::lib::core::OperationId op) {
        const auto args = graph_.opOperands(op), results = graph_.opResults(op);
        const auto first = graph_.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::dpiCall ? 2u : 1u;
        auto& held = held_[op];
        if (held.empty()) for (const auto result : results) held.emplace_back(graph_.valueWidth(result), 0, graph_.valueSigned(result));
        if (!phase_.empty() && phase_ != "general") {
            for (std::size_t i = 0; i < results.size(); ++i) cache_.insert_or_assign(results[i], held[i]);
            return;
        }
        if (executed_.insert(op).second && fire(op) && !zero(value(args[first - 1]))) {
            const auto events = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge").value_or(std::vector<std::string>{}).size();
            log(op, args.subspan(first, args.size() - first - events));
            uint64_t hash = 17;
            for (std::size_t i = first; i < args.size() - events; ++i) hash = hash * 131 + value(args[i]).getRawPtr()[0];
            for (std::size_t i = 0; i < results.size(); ++i) held[i] = normalize(results[i], SVInt(64, hash + i, false));
        }
        for (std::size_t i = 0; i < results.size(); ++i) cache_.insert_or_assign(results[i], held[i]);
    }
    SVInt value(::wolvrix::lib::core::ValueId id) {
        if (const auto found = cache_.find(id); found != cache_.end()) return found->second;
        if (const auto found = inputs_.find(id); found != inputs_.end()) return found->second;
        const auto op = graph_.valueDef(id);
        if (!op) return SVInt(graph_.valueWidth(id), 0, graph_.valueSigned(id));
        const auto kind = graph_.opKind(op);
        const auto args = graph_.opOperands(op);
        const auto a = [&](std::size_t i) { return value(args[i]); };
        SVInt result;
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
            const auto key = "edge/" + std::to_string(op.index); const bool current = !zero(a(0));
            result = SVInt(1, edge(::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "edge").value(), history_[key], current), false);
            pendingHistory_[key] = current;
            pulses_.insert_or_assign(id, result);
        } else if (kind == ::wolvrix::lib::dialect::grh::op::dpicCall || kind == ::wolvrix::lib::dialect::grhsim::op::dpiCall) { call(op); return cache_.at(id); }
        else if (kind == ::wolvrix::lib::dialect::grh::op::systemFunction || kind == ::wolvrix::lib::dialect::grhsim::op::systemFunction) {
            const auto name = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "name").value();
            const bool pure = ::wolvrix::lib::dialect::grh::systemFunctionEffect(graph_, op) == "pure";
            const auto sample = ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, "sampleId").value_or("grhsim.sample/" + std::string(graph_.getOperation(op).symbolText()));
            if (!pure && !phase_.empty() && phase_ != "general") {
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
        else if (kind == ::wolvrix::lib::dialect::grhsim::op::bitSelect) result = (a(0) & a(1)) | (~a(0) & a(2));
        else if (kind == ::wolvrix::lib::dialect::grhsim::op::prioritySelect) {
            const auto count = (args.size() - 1) / 2; result = a(args.size() - 1);
            for (std::size_t i = 0; i < count; ++i) if (!zero(a(i))) { result = a(count + i); break; }
        } else if (kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::arrayCreate) {
            std::vector<SVInt> parts;
            for (std::size_t i = 0; i < args.size(); ++i) parts.push_back(a(kind == ::wolvrix::lib::dialect::grh::op::concat ? i : args.size() - i - 1));
            result = SVInt::concat(parts);
        } else if (kind == ::wolvrix::lib::dialect::grh::op::replicate) result = a(0).replicate(SVInt(static_cast<uint64_t>(::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "rep").value())));
        else if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic) result = a(0).slice(::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "sliceEnd").value(), ::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "sliceStart").value());
        else if (kind == ::wolvrix::lib::dialect::grh::op::sliceDynamic) result = a(0).lshr(a(1));
        else if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray) {
            uint64_t row = 0; const auto shape = graph_.valueShape(args[0]);
            for (std::size_t i = 1; i < args.size(); ++i) row = row * shape[i - 1] + a(i).as<uint64_t>().value();
            result = a(0).lshr(SVInt(row * graph_.valueWidth(id)));
        } else if (kind == ::wolvrix::lib::dialect::grhsim::op::maskedOr) {
            result = SVInt(graph_.valueWidth(id), 0, graph_.valueSigned(id));
            if (const auto views = ::wolvrix::lib::core::readAttribute<std::vector<int64_t>>(graph_, op, "views")) {
                for (std::size_t i = 0; i < views->size(); i += 4)
                    if (!zero(a((*views)[i]).slice((*views)[i + 1], (*views)[i + 1])))
                        result |= a((*views)[i + 2]).lshr(SVInt(static_cast<uint64_t>((*views)[i + 3]))).trunc(graph_.valueWidth(id));
            } else for (int32_t i = 0; i < graph_.valueWidth(args[0]); ++i)
                if (!zero(a(0).slice(i, i))) result |= a(1).lshr(SVInt(static_cast<uint64_t>(i * graph_.valueWidth(id)))).trunc(graph_.valueWidth(id));
        } else throw std::runtime_error("Unsupported oracle op: " + std::string(::wolvrix::lib::core::toString(kind)));
        result = normalize(id, result); cache_.insert_or_assign(id, result); return result;
    }
    void write(::wolvrix::lib::core::OperationId op, std::unordered_map<::wolvrix::lib::core::OperationId, SVInt, ::wolvrix::lib::core::OperationIdHash>& next) {
        const auto kind = graph_.opKind(op);
        const auto args = graph_.opOperands(op);
        const bool converted = ::wolvrix::lib::dialect::grhsim::isWriter(kind), latch = kind == ::wolvrix::lib::dialect::grhsim::op::latchWrite || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
        const auto first = converted && !latch ? 1u : 0u;
        if (!fire(op) || zero(value(args[first]))) return;
        const auto target = graph_.findOperation(::wolvrix::lib::core::readAttribute<std::string>(graph_, op, latch ? "latchSymbol" : "regSymbol").value());
        const auto type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph_, target);
        const bool indexed = kind == ::wolvrix::lib::dialect::grhsim::op::writeArray || kind == ::wolvrix::lib::dialect::grhsim::op::writeArrayMask || kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
        const bool masked = latch || kind == ::wolvrix::lib::dialect::grhsim::op::writeMask || kind == ::wolvrix::lib::dialect::grhsim::op::writeArrayMask || kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
        const bool fill = kind == ::wolvrix::lib::dialect::grhsim::op::fill || kind == ::wolvrix::lib::dialect::grh::op::registerFillPort;
        const auto events = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "eventEdge").value_or(std::vector<std::string>{}).size();
        const auto end = args.size() - events, dataIndex = end - (masked ? 2 : 1);
        int64_t offset = 0, width = type.width;
        if (indexed) {
            const auto rank = dataIndex - first - 1;
            for (std::size_t i = 0; i < rank; ++i) {
                const auto index = value(args[first + 1 + i]).as<uint64_t>();
                if (!index || *index >= static_cast<uint64_t>(type.shape[i])) return;
                width /= type.shape[i]; offset += *index * width;
            }
        }
        auto data = value(args[dataIndex]);
        if (fill && data.getBitWidth() == static_cast<unsigned>(type.leafWidth()))
            data = data.replicate(SVInt(static_cast<uint64_t>(type.width / type.leafWidth())));
        data = data.resize(width);
        if (!masked) next.at(target).set(offset + width - 1, offset, data);
        else {
            // GRH mask writes use procedural if(mask[i]): zero or unknown
            // mask lanes hold their exact old value, including Z.
            const auto mask = value(args[end - 1]).resize(width);
            for (int32_t bit = 0; bit < width; ++bit)
                if (static_cast<bool>(mask[bit]))
                    next.at(target).set(offset + bit, offset + bit, data.slice(bit, bit));
        }
    }

    const ::wolvrix::lib::core::Graph& graph_;
    std::vector<std::string> probes_;
    std::unordered_map<::wolvrix::lib::core::OperationId, SVInt, ::wolvrix::lib::core::OperationIdHash> state_;
    std::unordered_map<::wolvrix::lib::core::ValueId, SVInt, ::wolvrix::lib::core::ValueIdHash> inputs_, cache_;
    std::unordered_map<::wolvrix::lib::core::ValueId, SVInt, ::wolvrix::lib::core::ValueIdHash> pulses_;
    std::unordered_map<::wolvrix::lib::core::OperationId, std::vector<SVInt>, ::wolvrix::lib::core::OperationIdHash> held_;
    std::unordered_map<::wolvrix::lib::core::OperationId, std::vector<SVInt>, ::wolvrix::lib::core::OperationIdHash> taskPrevious_;
    std::map<std::string, bool> history_, pendingHistory_;
    std::map<std::string, SVInt> samples_;
    std::map<std::string, SVInt> heldSamples_;
    const sim::SinkSchedule* schedule_ = nullptr;
    bool preserveUnknowns_ = false;
    std::string phase_;
    bool samplingEvents_ = false;
    std::set<::wolvrix::lib::core::OperationId, bool(*)(::wolvrix::lib::core::OperationId, ::wolvrix::lib::core::OperationId)> deferred_{[](auto a, auto b) { return a.index < b.index; }};
    std::unordered_set<::wolvrix::lib::core::OperationId, ::wolvrix::lib::core::OperationIdHash> executed_;
    std::vector<std::string> effects_;
    uint64_t random_ = 417, evaluations_ = 0;
    std::size_t historyUpdates_ = 0;
};
} // namespace grhsim_test
#endif
