#include "core/sample_replay.hpp"

#include "core/attributes.hpp"
#include "core/detail/serialization_ids.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/replay_eval.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <limits>
#include <tuple>

namespace wolvrix::lib::core::sample_replay {
namespace {

namespace grh = dialect::grh;
namespace sim = dialect::grhsim;
namespace partition = transform::partition;
using Bits = slang::SVInt;
using Value = std::optional<Bits>;

constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
constexpr unsigned maxRounds = 256;

enum class SourceKind { Input, ExternalValue, ExternalEffect, State, History };

struct Binding {
    SourceKind kind;
    uint32_t slot;
};

enum class Action { Pure, Read, Edge };
enum class EdgeMode { Rising, Falling, Both };

struct Step {
    OperationId op;
    OperationKind kind;
    Action action;
    uint32_t result;
    uint32_t operandBegin;
    uint32_t operandCount;
    uint32_t state = noSlot;
    EdgeMode edge{};
    std::optional<Bits> constant;
};

struct Writer {
    uint32_t state;
    int64_t order;
    uint32_t fire;
    uint32_t enable;
    uint32_t data;
    uint32_t mask;
    uint32_t indexBegin;
    uint32_t indexCount;
    bool fill;
};

std::pair<uint32_t, std::string_view> parseKey(const Object& object, char prefix) {
    std::string_view key = object.key;
    if (key.size() < 3 || key[0] != prefix || key[1] != ':')
        throw std::invalid_argument("Invalid sample object key " + object.key);
    uint32_t serial = 0;
    const auto [end, error] = std::from_chars(key.data() + 2, key.data() + key.size(), serial);
    if (error != std::errc{} || serial == 0)
        throw std::invalid_argument("Invalid sample object key " + object.key);
    return {serial - 1, key.substr(static_cast<std::size_t>(end - key.data()))};
}

bool canRepresent(const LogicalType& type) {
    return type.kind == ValueType::Logic && type.domain == LogicDomain::TwoState &&
           type.width > 0 && type.width <= Bits::MAX_BITS;
}

std::size_t bytesPerLeaf(const Object& object) {
    return (object.leafBits + 7u) / 8u;
}

Value decode(const Object& object, const std::optional<Payload>& payload, const LogicalType& type) {
    if (!payload || !canRepresent(type) || object.leafBits == 0)
        return std::nullopt;
    const auto leafBytes = bytesPerLeaf(object);
    const auto leaves = object.bits / object.leafBits;
    if (payload->size() != leaves * leafBytes)
        throw std::invalid_argument("Invalid payload length for sample object " + object.key);
    const auto bytes = std::as_bytes(std::span(*payload));
    if (leaves == 1 || object.leafBits % 8 == 0) {
        static_assert(std::endian::native == std::endian::little);
        return Bits(object.bits, bytes, type.isSigned);
    }
    Bits result(object.bits, 0, type.isSigned);
    for (uint32_t leaf = 0; leaf < leaves; ++leaf) {
        const auto low = static_cast<int32_t>(leaf * object.leafBits);
        result.set(low + static_cast<int32_t>(object.leafBits) - 1, low,
                   Bits(object.leafBits, bytes.subspan(leaf * leafBytes, leafBytes), false));
    }
    return result;
}

Payload encode(const Object& object, const Bits& value) {
    const auto leafBytes = bytesPerLeaf(object);
    const auto leaves = object.bits / object.leafBits;
    Payload result(leaves * leafBytes);
    if (leaves == 1 || object.leafBits % 8 == 0) {
        const auto* first = reinterpret_cast<const uint8_t*>(value.getRawPtr());
        std::copy_n(first, result.size(), result.begin());
        return result;
    }
    for (uint32_t leaf = 0; leaf < leaves; ++leaf) {
        const auto low = static_cast<int32_t>(leaf * object.leafBits);
        const auto bits = value.slice(low + static_cast<int32_t>(object.leafBits) - 1, low);
        const auto* first = reinterpret_cast<const uint8_t*>(bits.getRawPtr());
        std::copy_n(first, leafBytes, result.begin() + leaf * leafBytes);
    }
    return result;
}

bool isTrue(const Bits& value) {
    return static_cast<bool>(value.reductionOr());
}

struct Address {
    bool valid = true;
    int32_t first = 0;
    int32_t width;
};

Address address(const LogicalType& type, std::span<const uint32_t> indices,
                std::span<const Value> values) {
    Address result{true, 0, type.valueWidth()};
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto limit = static_cast<uint64_t>(type.shape.at(axis));
        const auto& bits = *values[indices[axis]];
        const auto index = bits.getRawPtr()[0];
        if (bits.hasUnknown() || bits.getActiveBits() > 64 || index >= limit)
            return {false, 0, 0};
        result.width /= static_cast<int32_t>(limit);
        result.first += static_cast<int32_t>(index) * result.width;
    }
    return result;
}

Issue dependencyIssue(std::span<const uint32_t> operands, std::span<const Issue> issues) {
    for (const auto operand : operands)
        if (issues[operand] != Issue::None)
            return issues[operand];
    return Issue::None;
}

} // namespace

struct ReplayPlan::Implementation {
    const Graph& graph;
    std::vector<Object> objects;
    std::vector<Binding> bindings;
    std::vector<LogicalType> valueTypes;
    std::vector<LogicalType> stateTypes;
    std::vector<uint32_t> stateObjects;
    std::vector<uint32_t> inputObjects;
    std::vector<uint32_t> externalObjects;
    std::vector<Step> steps;
    std::vector<Writer> writers;
    std::vector<uint32_t> operands;
    std::vector<std::pair<uint32_t, std::string>> textConstants;
    std::vector<Issue> initialIssues;
    std::map<std::string, uint64_t> unsupported;
    bool mustResample = false;

    Implementation(const Graph& graph, std::vector<Object> objects);
};

ReplayPlan::Implementation::Implementation(const Graph& graph, std::vector<Object> objects)
    : graph(graph), objects(std::move(objects)), bindings(this->objects.size()),
      valueTypes(graph.values().size()), stateTypes(this->objects.size()),
      initialIssues(graph.values().size(), Issue::MissingRecording) {
    const auto values = graph.values();
    const auto operations = graph.operations();
    const uint32_t maxValue = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
    const uint32_t maxOperation =
        operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<uint32_t> valueSlots(static_cast<std::size_t>(maxValue) + 1, noSlot);
    std::vector<uint32_t> stateSlots(static_cast<std::size_t>(maxOperation) + 1, noSlot);
    std::vector<uint32_t> sourceSlots(values.size(), noSlot);
    std::vector<uint8_t> inputValues(values.size());
    detail::forEachSerializedValue(graph, [&](uint32_t serial, ValueId value) {
        valueSlots[value.index] = serial - 1;
        valueTypes[serial - 1] = graph.valueLogicalType(value);
    });
    for (const auto& port : graph.inputPorts())
        inputValues[valueSlots[port.value.index]] = 1;
    for (const auto& port : graph.inoutPorts())
        inputValues[valueSlots[port.in.index]] = 1;

    for (uint32_t objectId = 0; objectId < this->objects.size(); ++objectId) {
        const auto& object = this->objects[objectId];
        const auto invalid = [&] {
            throw std::invalid_argument("Sample object does not match the checkpoint: " + object.key);
        };
        auto validateWidth = [&](const LogicalType& type) {
            const int64_t bits = type.kind == ValueType::Logic ? type.width :
                                  type.kind == ValueType::Real ? 64 : 0;
            if (object.bits != bits || (bits && (!object.leafBits || bits % object.leafBits)))
                invalid();
        };
        if (object.category == "register" || object.category == "memory") {
            const auto [slot, suffix] = parseKey(object, 'o');
            if (slot >= operations.size()) invalid();
            const auto op = operations[slot];
            const auto kind = graph.opKind(op);
            auto& type = stateTypes[objectId];
            if (suffix == ":history" && kind == sim::op::edgeDetect && object.category == "register") {
                bindings[objectId] = {SourceKind::History, slot};
                type = {ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
            } else if (suffix.empty() && (kind == grh::op::registerDecl || kind == grh::op::latch)) {
                bindings[objectId] = {SourceKind::State, slot};
                type = grh::stateLogicalType(graph, op);
                if ((object.category == "memory") != !type.shape.empty())
                    invalid();
            } else {
                invalid();
            }
            validateWidth(type);
            if (type.kind == ValueType::Logic && object.leafBits != static_cast<uint32_t>(type.leafWidth()))
                invalid();
            if (stateSlots[op.index] != noSlot) invalid();
            stateSlots[op.index] = objectId;
            stateObjects.push_back(objectId);
        } else if (object.category == "external" && object.key.starts_with("o:")) {
            const auto [slot, suffix] = parseKey(object, 'o');
            if (slot >= operations.size() || suffix != ":effect" || object.bits != 0 ||
                object.leafBits != 0 || operationEffect(graph, operations[slot]) != OpEffect::External ||
                !graph.opResults(operations[slot]).empty())
                invalid();
            bindings[objectId] = {SourceKind::ExternalEffect, slot};
        } else {
            const auto [slot, suffix] = parseKey(object, 'v');
            if (slot >= values.size() || !suffix.empty() || sourceSlots[slot] != noSlot) invalid();
            validateWidth(valueTypes[slot]);
            const auto def = graph.valueDef(values[slot]);
            if (object.category == "input" && inputValues[slot]) {
                bindings[objectId] = {SourceKind::Input, slot};
                inputObjects.push_back(objectId);
            } else if (object.category == "external" && def &&
                       operationEffect(graph, def) == OpEffect::External) {
                bindings[objectId] = {SourceKind::ExternalValue, slot};
                externalObjects.push_back(objectId);
            } else {
                invalid();
            }
            sourceSlots[slot] = objectId;
        }
    }

    for (uint32_t slot = 0; slot < values.size(); ++slot)
        if (inputValues[slot] && sourceSlots[slot] == noSlot)
            throw std::invalid_argument("Sample side table omits input v:" + std::to_string(slot + 1));

    steps.reserve(operations.size());
    std::vector<uint8_t> stateDependent(values.size());
    for (const auto op : partition::topologicalOperations(graph)) {
        const auto kind = graph.opKind(op);
        const auto effect = operationEffect(graph, op);
        const auto results = graph.opResults(op);
        if (effect == OpEffect::External) {
            for (const auto value : results)
                initialIssues[valueSlots[value.index]] = Issue::External;
            continue;
        }
        if (effect == OpEffect::Declaration)
            continue;
        const auto args = graph.opOperands(op);
        if (sim::isWriter(kind)) {
            const auto target = sim::writerTarget(graph, op);
            if (!target || stateSlots[target.index] == noSlot)
                throw std::invalid_argument("Sample side table omits written state " + graph.operationDisplayName(op));
            const auto data = sim::writerDataOperandIndex(kind, args.size()).value();
            const bool latch = kind == sim::op::latchWritePort;
            const bool indexed = kind == sim::op::registerWriteArrayPort ||
                                 kind == sim::op::registerWriteArrayMaskPort;
            Writer writer{
                stateSlots[target.index], readAttribute<int64_t>(graph, op, "writerOrder").value(),
                latch ? noSlot : valueSlots[args[0].index], valueSlots[args[latch ? 0 : 1].index],
                valueSlots[args[data].index],
                data + 1 < args.size() ? valueSlots[args.back().index] : noSlot,
                static_cast<uint32_t>(operands.size()), indexed ? static_cast<uint32_t>(data - 2) : 0,
                kind == sim::op::registerFillPort
            };
            for (uint32_t i = 0; i < writer.indexCount; ++i)
                operands.push_back(valueSlots[args[2 + i].index]);
            writers.push_back(writer);
            mustResample |= latch;
            continue;
        }
        if (kind == grh::op::constant && results.size() == 1) {
            const auto slot = valueSlots[results.front().index];
            if (valueTypes[slot].kind == ValueType::String) {
                textConstants.emplace_back(slot, readAttribute<std::string>(graph, op, "constValue").value());
                continue;
            }
        }
        if (results.size() != 1 || !canRepresent(valueTypes[valueSlots[results.front().index]])) {
            if (!results.empty() || effect != OpEffect::Pure)
                ++unsupported[std::string(toString(kind))];
            for (const auto value : results)
                initialIssues[valueSlots[value.index]] = Issue::MissingSemantics;
            continue;
        }
        Step step{op, kind, Action::Pure, valueSlots[results.front().index],
                  static_cast<uint32_t>(operands.size()), static_cast<uint32_t>(args.size()),
                  noSlot, EdgeMode::Both, std::nullopt};
        for (const auto arg : args)
            operands.push_back(valueSlots[arg.index]);
        if (partition::isRead(kind)) {
            step.action = Action::Read;
            const auto declaration = partition::stateDeclaration(graph, op);
            if (!declaration || stateSlots[declaration.index] == noSlot)
                throw std::invalid_argument("Sample side table omits read state " + graph.operationDisplayName(op));
            step.state = stateSlots[declaration.index];
            stateDependent[step.result] = 1;
        } else if (kind == sim::op::edgeDetect) {
            step.action = Action::Edge;
            step.state = stateSlots[op.index];
            if (step.state == noSlot)
                throw std::invalid_argument("Sample side table omits edge history " + graph.operationDisplayName(op));
            const auto edge = readAttribute<std::string>(graph, op, "edge").value();
            step.edge = edge == "posedge" ? EdgeMode::Rising : edge == "negedge" ? EdgeMode::Falling : EdgeMode::Both;
            mustResample |= stateDependent[operands[step.operandBegin]];
        } else if (kind == grh::op::constant) {
            step.constant = transform::detail::evaluateReplayLogicOperation(graph, op, {}, kind);
        } else {
            for (const auto arg : args) {
                stateDependent[step.result] |= stateDependent[valueSlots[arg.index]];
            }
        }
        steps.push_back(std::move(step));
    }
    std::stable_sort(writers.begin(), writers.end(), [](const Writer& a, const Writer& b) {
        return std::tie(a.state, a.order) < std::tie(b.state, b.order);
    });
    std::ranges::sort(textConstants, {}, &std::pair<uint32_t, std::string>::first);
}

std::string_view issueName(Issue issue) noexcept {
    switch (issue) {
    case Issue::None: return "none";
    case Issue::MissingSemantics: return "missing-operation-semantics";
    case Issue::Event: return "event-or-clock-edge";
    case Issue::MultipleWrites: return "multiple-writes";
    case Issue::External: return "external-source";
    case Issue::MissingRecording: return "missing-recording";
    case Issue::StateValue: return "state-value";
    }
    return "unknown";
}

ReplayPlan::ReplayPlan(const Graph& graph, std::vector<Object> objects)
    : implementation_(std::make_shared<const Implementation>(graph, std::move(objects))) {}

std::size_t ReplayPlan::valueCount() const noexcept {
    return implementation_->valueTypes.size();
}

uint32_t ReplayPlan::stateDeclarationOrdinal(std::size_t object) const {
    const auto& binding = implementation_->bindings.at(object);
    return binding.kind == SourceKind::State ? binding.slot + 1 : 0;
}

PhaseResult ReplayPlan::replay(const PhaseInput& input) const {
    const auto& plan = *implementation_;
    if (input.initial.size() != plan.objects.size() || input.inputs.size() != plan.objects.size())
        throw std::invalid_argument("Initial state and input dimensions do not match the sample object table");
    PhaseResult result;
    result.values.resize(valueCount());
    result.textValues.reserve(plan.textConstants.size());
    for (const auto& [slot, text] : plan.textConstants)
        result.textValues.emplace_back(slot, text);
    result.final.resize(plan.objects.size());
    result.stateIssues.resize(plan.objects.size());
    result.writes.resize(plan.objects.size());
    auto& values = result.values;
    auto& stateIssues = result.stateIssues;
    auto issues = plan.initialIssues;
    std::vector<Value> state(plan.objects.size());
    for (const auto object : plan.stateObjects) {
        const auto& type = plan.stateTypes[object];
        state[object] = decode(plan.objects[object], input.initial[object], type);
        if (!state[object])
            stateIssues[object] = canRepresent(type) ? Issue::MissingRecording : Issue::MissingSemantics;
    }
    for (const auto object : plan.inputObjects) {
        const auto slot = plan.bindings[object].slot;
        values[slot] = decode(plan.objects[object], input.inputs[object], plan.valueTypes[slot]);
        issues[slot] = values[slot] ? Issue::None : Issue::MissingRecording;
    }
    std::vector<uint32_t> sourceCalls(plan.objects.size());
    for (const auto source : plan.externalObjects) {
        const auto slot = plan.bindings[source].slot;
        values[slot] = decode(plan.objects[source], input.initial[source], plan.valueTypes[slot]);
        issues[slot] = values[slot] ? Issue::None : Issue::External;
    }
    for (const auto& event : input.external) {
        if (event.object >= plan.objects.size())
            throw std::invalid_argument("External event has unknown sample object ID");
        const auto binding = plan.bindings[event.object];
        if (binding.kind == SourceKind::ExternalEffect)
            continue;
        if (binding.kind != SourceKind::ExternalValue)
            throw std::invalid_argument("External event references a non-external sample object");
        const auto slot = binding.slot;
        ++sourceCalls[event.object];
        // A unique return is usable by the phase. Multiple ordered calls need
        // call-site scheduling to determine which return each reader observed.
        values[slot] = sourceCalls[event.object] == 1
            ? decode(plan.objects[event.object], event.value, plan.valueTypes[slot]) : std::nullopt;
        issues[slot] = values[slot] ? Issue::None : Issue::External;
    }
    result.missingOperations = plan.unsupported;

    // Fold all SSA results from the phase-start snapshot. Later rounds only
    // serve end-state verification, and preserve these initial SSA results.
    std::vector<Value> startValues;
    std::vector<Bits> arguments;
    for (unsigned round = 0; round < maxRounds; ++round) {
        bool anotherRound = false;
        for (const auto& step : plan.steps) {
            const auto slots = std::span(plan.operands).subspan(step.operandBegin, step.operandCount);
            auto& issue = issues[step.result];
            issue = dependencyIssue(slots, issues);
            if (issue != Issue::None) {
                values[step.result].reset();
                if (step.action == Action::Edge)
                    stateIssues[step.state] = issue;
                continue;
            }
            if (step.action == Action::Read) {
                if (!state[step.state] || stateIssues[step.state] != Issue::None) {
                    values[step.result].reset();
                    issue = stateIssues[step.state];
                    continue;
                }
                const auto& type = plan.valueTypes[step.result];
                const auto access = address(plan.stateTypes[step.state], slots, values);
                values[step.result] = access.valid
                    ? state[step.state]->slice(access.first + type.width - 1, access.first)
                    : Bits(type.width, 0, false);
                values[step.result]->setSigned(type.isSigned);
            } else if (step.action == Action::Edge) {
                if (!state[step.state] || stateIssues[step.state] != Issue::None) {
                    values[step.result].reset();
                    issue = stateIssues[step.state];
                    continue;
                }
                const bool old = isTrue(*state[step.state]);
                const bool current = isTrue(*values[slots.front()]);
                const bool pulse = old != current &&
                    (step.edge == EdgeMode::Both || (step.edge == EdgeMode::Rising) == current);
                values[step.result] = Bits(1, pulse, false);
                state[step.state] = Bits(1, current, false);
                ++result.writes[step.state];
            } else if (step.constant) {
                values[step.result] = *step.constant;
            } else {
                arguments.clear();
                if (std::ranges::any_of(slots, [&](uint32_t slot) { return !values[slot]; })) {
                    values[step.result].reset();
                    issue = Issue::MissingSemantics;
                    continue;
                }
                for (const auto slot : slots)
                    arguments.push_back(*values[slot]);
                values[step.result] = transform::detail::evaluateReplayLogicOperation(plan.graph, step.op,
                                                                                       arguments, step.kind);
                if (!values[step.result]) {
                    issue = Issue::MissingSemantics;
                    if (round == 0)
                        ++result.missingOperations[std::string(toString(step.kind))];
                }
            }
        }

        for (const auto& writer : plan.writers) {
            const auto falseGuard = [&](uint32_t slot) { return values[slot] && !isTrue(*values[slot]); };
            if ((writer.fire != noSlot && falseGuard(writer.fire)) || falseGuard(writer.enable) ||
                (writer.mask != noSlot && falseGuard(writer.mask)))
                continue;
            auto& stateIssue = stateIssues[writer.state];
            if (!state[writer.state] || stateIssue != Issue::None)
                continue;
            const auto indices = std::span(plan.operands).subspan(writer.indexBegin, writer.indexCount);
            const auto propagate = [&](uint32_t slot, Issue fallback) {
                if (slot != noSlot && !values[slot] && stateIssue == Issue::None)
                    stateIssue = issues[slot] == Issue::None ? fallback : issues[slot];
            };
            propagate(writer.fire, Issue::Event);
            propagate(writer.enable, Issue::MissingSemantics);
            propagate(writer.mask, Issue::MissingSemantics);
            for (const auto index : indices)
                propagate(index, Issue::MissingSemantics);
            if (stateIssue != Issue::None)
                continue;
            const auto& type = plan.stateTypes[writer.state];
            const auto access = address(type, indices, values);
            if (!access.valid)
                continue;
            propagate(writer.data, Issue::MissingSemantics);
            if (stateIssue != Issue::None)
                continue;
            ++result.writes[writer.state];
            auto& previous = *state[writer.state];
            const auto& data = *values[writer.data];
            const auto high = access.first + access.width - 1;
            const bool fullWidth = access.width == type.width;
            if (writer.fill && static_cast<int32_t>(data.getBitWidth()) != access.width) {
                const auto leafWidth = type.leafWidth();
                for (auto low = access.first; low <= high; low += leafWidth) {
                    if (exactlyEqual(previous.slice(low + leafWidth - 1, low), data))
                        continue;
                    previous.set(low + leafWidth - 1, low, data);
                    anotherRound = true;
                }
                continue;
            }
            const auto original = fullWidth ? previous : previous.slice(high, access.first);
            auto next = writer.mask == noSlot ? data :
                (original & ~*values[writer.mask]) | (data & *values[writer.mask]);
            if (exactlyEqual(original, next))
                continue;
            if (fullWidth) {
                next.setSigned(type.isSigned);
                previous = std::move(next);
            } else {
                previous.set(high, access.first, next);
            }
            anotherRound = true;
        }
        if (!anotherRound || !plan.mustResample)
            break;
        if (round == 0)
            startValues = values;
        if (round + 1 == maxRounds) {
            for (const auto object : plan.stateObjects)
                if (stateIssues[object] == Issue::None)
                    stateIssues[object] = Issue::Event;
        }
    }
    if (!startValues.empty())
        values = std::move(startValues);
    for (const auto object : plan.stateObjects)
        if (state[object] && stateIssues[object] == Issue::None)
            result.final[object] = encode(plan.objects[object], *state[object]);
    return result;
}

std::vector<Mismatch> ReplayPlan::verify(const PhaseResult& result, const Snapshot& expected,
                                         std::span<const uint32_t> recordedWrites) const {
    const auto& plan = *implementation_;
    if (expected.size() != plan.objects.size() || recordedWrites.size() != plan.objects.size())
        throw std::invalid_argument("Expected state and write-count dimensions do not match the sample object table");
    std::vector<Mismatch> mismatches;
    for (const auto object : plan.stateObjects) {
        Issue issue = result.stateIssues[object];
        if (issue == Issue::None && !expected[object])
            issue = Issue::MissingRecording;
        if (issue == Issue::None && result.final[object] != expected[object]) {
            if (plan.bindings[object].kind == SourceKind::History ||
                (result.writes[object] == 0) != (recordedWrites[object] == 0))
                issue = Issue::Event;
            else if (result.writes[object] > 1 || recordedWrites[object] > 1)
                issue = Issue::MultipleWrites;
            else
                issue = Issue::StateValue;
        }
        if (issue != Issue::None)
            mismatches.push_back({object, issue});
    }
    return mismatches;
}

} // namespace wolvrix::lib::core::sample_replay
