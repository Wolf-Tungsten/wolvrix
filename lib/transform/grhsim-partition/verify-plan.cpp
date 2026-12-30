#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-partition/commit-plan.hpp"
#include "transform/grhsim-partition/war-policy.hpp"

#include "local-internal.hpp"
#include "../grhsim-emit/shape-internal.hpp"
#include "../grhsim-simplify/local-rules.hpp"
#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "shape-decisions.hpp"
#include "skeleton-decisions.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cctype>
#include <ranges>
#include <set>
#include <span>
#include <tuple>

namespace wolvrix::lib::transform::partition {
namespace {

using namespace core;
using emit::ActivityPlan;
using emit::activityWordBits;
using emit::inlineActivityWords;
using emit::Shape;
using emit::Statement;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

// Node, boundary and state checks have very different costs. Distribute
// small contiguous blocks of each kind, retaining row-indexed diagnostics.
template<class Body>
void checkRows(std::size_t count, std::size_t threads, Body body)
{
    constexpr std::size_t block = 32;
    const auto workers = std::min((count + block - 1) / block, std::max<std::size_t>(1, threads));
    simplify::parallelFor(workers, workers, [&](std::size_t worker) {
        for (auto first = worker * block; first < count; first += workers * block)
            for (auto i = first; i < std::min(first + block, count); ++i)
                body(i);
    });
}

bool validDemand(const Graph& graph, const Schedule& schedule, const Shape& shape, const Boundaries& boundaries) {
    if (shape.activity.demand != schedule.demand) return false;
    if (!schedule.demand) return shape.bank.empty();
    const auto& demand = *schedule.demand;
    if (shape.bank.size() != demand.writers.size() || demand.resetValues.size() != shape.bank.size() ||
        shape.boundarySlots.size() != schedule.boundaries.size()) return false;
    std::unordered_map<OperationId, std::string_view, OperationIdHash> fires;
    for (const auto& [detector, name] : shape.eventDetectorSlots) fires.emplace(detector,name);
    std::unordered_set<OperationId, OperationIdHash> banked;
    const auto order = storageOrder(schedule);
    for (size_t i = 0; i < shape.bank.size(); ++i) {
        const auto& row = shape.bank[i];
        if (i >= order.states.size() || row.state != order.states[i]) return false;
        const auto& state = schedule.states[row.state];
        const auto w = demand.writers[i];
        if (state.nba.size() != 1 || state.nba[0] != w || !state.readers.empty() || !state.writers.empty() ||
            !banked.insert(state.declaration).second || graph.opKind(w) != sim::op::registerWritePort ||
            stateDeclaration(graph,w) != state.declaration || !demand.resetValues.contains(w) ||
            row.resetValue != demand.resetValues.at(w)) return false;
        const auto a = graph.opOperands(w);
        auto detector = graph.valueDef(a[0]);
        if (!detector || graph.opKind(detector) != sim::op::edgeDetect || row.fire.empty() ||
            (fires.contains(detector) && fires.at(detector) != row.fire)) return false;
        const auto slot = boundaries.find(a[2]);
        if (slot == boundaries.end() || !schedule.boundaries[slot->second].nba ||
            shape.boundarySlots[slot->second] != row.delta ||
            row.delta != emit::shape_detail::storageCellName("grh_storage_",0,i) ||
            row.cell != emit::shape_detail::storageCellName("grh_state_",0,i) ||
            !simplify::nativeScalar(graph,a[2]) || graph.valueWidth(a[2]) != 64 || graph.valueSigned(a[2]) ||
            graph.valueWidth(a[1]) != 1) return false;
        if (const auto bits = simplify::logicConstant(graph,a[1])) {
            if (row.clear != emit::shape_detail::hexWord(bits->getRawPtr()[0])) return false;
        } else if (!boundaries.contains(a[1]) || shape.boundarySlots[boundaries.at(a[1])] != row.clear) return false;
    }
    for (const auto& [task,program] : demand.tasks) {
        const auto operands = graph.opOperands(task);
        const auto proc = readAttribute<std::string>(graph,task,"procKind");
        if (graph.opKind(task) != sim::op::systemTask || isDelayedDisplay(graph,task) ||
            !graph.opResults(task).empty() || !isEdgeDrivenCall(graph,task) || eventGate(graph,task).size()!=1 ||
            proc == "initial" || proc == "final" || operands.size()<2 || simplify::logicConstant(graph,operands[1]) ||
            program.arguments.empty()) return false;
        for (size_t i=0; i<program.terms.size(); ++i) {
            const auto& t = program.terms[i];
            if (t.kind == OperationKind{}) {
                if (t.state || t.inputs.size()!=1 || t.inputs[0]<2 || t.inputs[0]>=operands.size() ||
                    t.type != graph.valueLogicalType(operands[t.inputs[0]])) return false;
                continue;
            }
            if (t.type.kind != ValueType::Logic || t.type.domain != LogicDomain::TwoState ||
                !t.type.shape.empty() || t.type.isSigned || t.type.width<1 || t.type.width>64) return false;
            if (t.kind == grh::op::registerReadPort) {
                if (!banked.contains(t.state) || !t.inputs.empty() || t.type.width != 64) return false;
                continue;
            }
            size_t arity = 0;
            if (t.kind == grh::op::assign || t.kind == grh::op::reduceOr) arity = 1;
            if (t.kind == grh::op::add || t.kind == grh::op::div ||
                t.kind == grh::op::bitAnd || t.kind == grh::op::bitOr) arity = 2;
            if (t.kind == grh::op::mux) arity = 3;
            if (!arity || t.inputs.size() != arity || t.state) return false;
            for (auto input : t.inputs) {
                if (input >= i) return false;
                const auto& type = program.terms[input].type;
                if (type.kind != ValueType::Logic || !type.shape.empty() || type.isSigned ||
                    type.domain != LogicDomain::TwoState || type.width < 1 || type.width > 64) return false;
            }
        }
        for (auto index : program.arguments) if (index >= program.terms.size()) return false;
    }
    return true;
}


std::optional<std::pair<std::size_t, std::size_t>> storageCell(std::string_view name)
{
    constexpr std::string_view prefix = "grh_storage_";
    if (!name.starts_with(prefix))
        return std::nullopt;
    const auto bracket = name.find('[', prefix.size());
    if (bracket == std::string_view::npos || !name.ends_with(']'))
        return std::nullopt;
    std::size_t pool = 0;
    std::size_t cell = 0;
    const auto poolParse = std::from_chars(name.data() + prefix.size(), name.data() + bracket, pool);
    const auto cellParse = std::from_chars(name.data() + bracket + 1, name.data() + name.size() - 1, cell);
    if (poolParse.ec != std::errc{} || poolParse.ptr != name.data() + bracket ||
        cellParse.ec != std::errc{} || cellParse.ptr != name.data() + name.size() - 1)
        return std::nullopt;
    return std::pair{pool, cell};
}

void checkBoundaryStorage(const Shape& shape, const partition::Schedule& schedule,
                          std::vector<std::string>& issues)
{
    if (schedule.partitionMode != partition::PartitionMode::EventTwoLayer)
        return;
    if (shape.boundarySlots.size() != schedule.boundaries.size() ||
        shape.boundaryValues.size() != schedule.boundaries.size()) {
        issues.emplace_back("Event-two-layer boundary slots differ from the stage-two checkpoint");
        return;
    }
    std::vector<std::size_t> poolSizes;
    for (std::size_t pool = 0; ; ++pool) {
        const auto marker = " grh_storage_" + std::to_string(pool) + "{};";
        const auto declaration = std::ranges::find_if(shape.members, [&](const std::string& member) {
            return member.starts_with("std::array<") && member.ends_with(marker);
        });
        if (declaration == shape.members.end())
            break;
        const auto typeBegin = declaration->find('<') + 1;
        std::size_t depth = 1;
        std::size_t comma = std::string::npos;
        for (std::size_t i = typeBegin; i < declaration->size(); ++i) {
            if ((*declaration)[i] == '<') ++depth;
            else if ((*declaration)[i] == '>') --depth;
            else if ((*declaration)[i] == ',' && depth == 1) {
                comma = i;
                break;
            }
        }
        std::size_t size = 0;
        if (comma == std::string::npos) {
            issues.emplace_back("Event-two-layer storage pool has no cell count");
            return;
        }
        const auto countBegin = comma + 1;
        const auto poolEnd = declaration->rfind('>', declaration->find(marker));
        auto countText = std::string_view(*declaration).substr(countBegin, poolEnd - countBegin);
        while (!countText.empty() && countText.front() == ' ') countText.remove_prefix(1);
        while (!countText.empty() && countText.back() == ' ') countText.remove_suffix(1);
        const auto parsed = std::from_chars(countText.data(), countText.data() + countText.size(), size);
        if (parsed.ec != std::errc{} || parsed.ptr != countText.data() + countText.size()) {
            issues.emplace_back("Event-two-layer storage pool has an invalid cell count");
            return;
        }
        poolSizes.push_back(size);
    }
    const auto declaredSlot = [&](std::string_view name) {
        const auto cell = storageCell(name);
        return cell && cell->first < poolSizes.size() && cell->second < poolSizes[cell->first];
    };
    std::unordered_set<std::string_view> slots;
    slots.reserve(shape.boundarySlots.size());
    for (std::size_t i = 0; i < shape.boundarySlots.size(); ++i) {
        if (shape.boundaryValues[i] != schedule.boundaries[i].value)
            issues.emplace_back("Event-two-layer boundary value order differs from the stage-two checkpoint");
        if (shape.stringLiterals.contains(schedule.boundaries[i].value)) {
            if (!shape.boundarySlots[i].empty())
                issues.emplace_back("Event-two-layer string literal boundary has a storage slot");
            continue;
        }
        if (!declaredSlot(shape.boundarySlots[i]) ||
            !slots.insert(shape.boundarySlots[i]).second)
            issues.emplace_back("Event-two-layer boundary has no unique declared persistent slot for " +
                                std::to_string(schedule.boundaries[i].value.index));
    }
    slots.clear();
    for (const auto& [detector, slot] : shape.eventDetectorSlots)
        if (!declaredSlot(slot) || !slots.insert(slot).second)
            issues.emplace_back("Event detector has no unique declared persistent slot for " +
                                std::to_string(detector.index));
}

void checkOutputStorage(const Graph& graph, const partition::Schedule& schedule, const Shape& shape,
                        std::vector<std::string>& issues)
{
    if (schedule.partitionMode != partition::PartitionMode::EventTwoLayer)
        return;
    std::unordered_map<ValueId, const std::string*, ValueIdHash> outputSlots;
    for (const auto& [value, slot] : shape.outputValueSlots) {
        if (slot.empty() || !outputSlots.emplace(value, &slot).second)
            issues.emplace_back("Event-two-layer has a duplicate or empty Output phase slot");
    }
    const auto outputSlot = [&](ValueId value) -> const std::string* {
        const auto it = outputSlots.find(value);
        return it == outputSlots.end() ? nullptr : it->second;
    };
    std::unordered_set<OperationId, OperationIdHash> outputDefinitions(
        schedule.cones.output.begin(), schedule.cones.output.end());
    std::unordered_set<ValueId, ValueIdHash> expectedValues;
    const auto import = [&](ValueId value) {
        if (!outputDefinitions.contains(graph.valueDef(value))) expectedValues.insert(value);
    };
    for (const auto& port : graph.outputPorts()) import(port.value);
    for (const auto& port : graph.inoutPorts()) {
        import(port.out);
        import(port.oe);
    }
    std::vector<OperationId> displays;
    for (const auto operation : graph.operations()) {
        if (!partition::isDelayedDisplay(graph, operation)) continue;
        displays.push_back(operation);
        for (const auto value : graph.opOperands(operation).subspan(2)) import(value);
    }
    for (const auto operation : schedule.cones.output) {
        for (const auto result : graph.opResults(operation)) expectedValues.insert(result);
        for (const auto operand : graph.opOperands(operation)) import(operand);
    }
    std::erase_if(expectedValues, [&](ValueId value) { return shape.stringLiterals.contains(value); });
    if (expectedValues.size() != shape.outputValueSlots.size() ||
        std::ranges::any_of(expectedValues, [&](ValueId value) { return !outputSlots.contains(value); }))
        issues.emplace_back("Event-two-layer Output phase slots do not cover its definitions and imports");
    // Index common declarations once. Retain substring matching for compound statements.
    std::unordered_set<std::string_view> locals;
    for (const auto& statement : shape.output) {
        const std::string_view text = statement.code;
        for (auto pos = text.find("{};"); pos != text.npos; pos = text.find("{};", pos + 3)) {
            const auto start = text.find_last_of(" \t\n", pos) + 1;
            locals.insert(text.substr(start, pos - start));
        }
    }
    for (const auto& [value, slot] : shape.outputValueSlots) {
        if (const auto cell = storageCell(slot)) {
            const auto poolName = " grh_storage_" + std::to_string(cell->first) + "{};";
            if (std::ranges::none_of(shape.members, [&](const std::string& member) {
                    return member.ends_with(poolName);
                }))
                issues.emplace_back("Event-two-layer Output storage pool is undeclared for " +
                                    graph.valueDisplayName(value));
        } else if (!locals.contains(slot)) {
            const auto declaration = slot + "{};";
            if (std::ranges::none_of(shape.output, [&](const Statement& statement) {
                    return statement.code.find(declaration) != std::string::npos;
                }))
                issues.emplace_back("Event-two-layer Output local is undeclared for " +
                                    graph.valueDisplayName(value));
        }
    }
    for (const auto operation : schedule.cones.output) {
        for (const auto value : graph.opResults(operation)) {
            if (shape.stringLiterals.contains(value)) continue;
            if (!outputSlot(value))
                issues.emplace_back("Event-two-layer Output definition has no phase slot for " +
                                    graph.valueDisplayName(value));
        }
    }
    // Check each boundary against its Output definition, including duplicate boundary rows.
    for (std::size_t i = 0; i < std::min(schedule.boundaries.size(), shape.boundarySlots.size()); ++i) {
        const auto value = schedule.boundaries[i].value;
        const auto* slot = outputSlot(value);
        if (slot && *slot == shape.boundarySlots[i] && !shape.stringLiterals.contains(value) &&
            outputDefinitions.contains(graph.valueDef(value)))
            issues.emplace_back("Event-two-layer Output definition aliases its Compute boundary slot for " +
                                graph.valueDisplayName(value));
    }
    for (const auto& port : graph.outputPorts())
        if (!shape.stringLiterals.contains(port.value) && !outputSlot(port.value))
            issues.emplace_back("Event-two-layer output has no Output phase source for " + port.name);
    for (const auto& port : graph.inoutPorts()) {
        for (const auto [name, value] : {std::pair{port.name + "_out", port.out},
                                         std::pair{port.name + "_oe", port.oe}})
            if (!outputSlot(value))
                issues.emplace_back("Event-two-layer output has no Output phase source for " + name);
    }
    if (!schedule.cones.activityDrivenOutputs && shape.outputPorts.empty() &&
        shape.afterOutput.size() == graph.outputPorts().size() + graph.inoutPorts().size() * 2) {
        for (std::size_t i = 0; i < graph.outputPorts().size(); ++i) {
            const auto value = graph.outputPorts()[i].value;
            const auto literal = shape.stringLiterals.find(value);
            const auto* slot = literal == shape.stringLiterals.end() ? outputSlot(value) : &literal->second;
            if (slot && shape.afterOutput[i].code.find(*slot) == std::string::npos)
                issues.emplace_back("Event-two-layer port publication bypasses Output phase storage for " +
                                    graph.outputPorts()[i].name);
        }
        auto index = graph.outputPorts().size();
        for (const auto& port : graph.inoutPorts()) {
            for (const auto [name, value] : {std::pair{port.name + "_out", port.out},
                                             std::pair{port.name + "_oe", port.oe}}) {
                const auto* slot = outputSlot(value);
                if (slot && shape.afterOutput[index].code.find(*slot) == std::string::npos)
                    issues.emplace_back("Event-two-layer port publication bypasses Output phase storage for " + name);
                ++index;
            }
        }
    }
    if (displays.empty()) return;
    std::unordered_map<OperationId, const Statement*, OperationIdHash> sites;
    for (const auto operation : displays) sites.emplace(operation, nullptr);
    for (const auto& node : shape.nodes) {
        for (const auto& statement : node) {
            const auto found = sites.find(statement.operation);
            if (found != sites.end() && !found->second) found->second = &statement;
        }
    }
    for (const auto operation : displays) {
        const auto* statement = sites.at(operation);
        if (!statement) {
            issues.emplace_back("Event-two-layer delayed display has no Compute statement");
            continue;
        }
        const auto args = graph.opOperands(operation).subspan(2);
        for (const auto value : args) {
            const auto literal = shape.stringLiterals.find(value);
            const auto* slot = literal == shape.stringLiterals.end() ? outputSlot(value) : &literal->second;
            if (!slot || statement->code.find(*slot) == std::string::npos)
                issues.emplace_back("Event-two-layer delayed display bypasses its Output phase value " +
                                    graph.valueDisplayName(value));
        }
    }
}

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

std::vector<OperationId> expectedDecoderStatements(const Schedule& schedule, const Node& node,
                                                  const LocalNode* local)
{
    struct FamilyMembers {
        std::vector<OperationId> members;
        bool emitted = false;
    };
    std::unordered_map<OperationId, std::size_t, OperationIdHash> operations;
    std::vector<FamilyMembers> families(node.decodeFamilies.size());
    for (std::size_t i = 0; i < node.decodeFamilies.size(); ++i) {
        const auto family = node.decodeFamilies[i];
        if (family >= schedule.decodeFamilies.size()) continue;
        for (const auto& row : schedule.decodeFamilies[family].rows)
            operations.emplace(row.operation, i);
    }
    for (const auto op : node.members)
        if (const auto found = operations.find(op); found != operations.end())
            families[found->second].members.push_back(op);

    std::vector<OperationId> expected;
    expected.reserve(node.members.size());
    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto op = node.members[i];
        if (const auto found = operations.find(op); found != operations.end()) {
            auto& family = families[found->second];
            if (!family.emitted) {
                expected.insert(expected.end(), family.members.begin(), family.members.end());
                family.emitted = true;
            }
        } else if (!local || !local->members[i].omit) {
            expected.push_back(op);
        }
    }
    return expected;
}

using EventReads = std::unordered_set<ValueId, ValueIdHash>;

bool hasContinuationCode(std::string_view code, std::string_view assignment)
{
    for (auto offset = code.find(assignment); offset != std::string_view::npos;
         offset = code.find(assignment, offset + assignment.size())) {
        if (offset == 0 || code[offset - 1] == '\n') return true;
    }
    return false;
}

bool eventPulsesAreObserved(const Graph& graph, const Schedule& schedule)
{
    EventReads outputs;
    for (const auto& port : graph.outputPorts())
        outputs.insert(port.value);
    for (const auto& port : graph.inoutPorts()) {
        outputs.insert(port.out);
        outputs.insert(port.oe);
    }
    std::vector<ValueId> pending;
    for (const auto operation : schedule.cones.event) {
        if (graph.opKind(operation) == sim::op::edgeDetect) {
            const auto results = graph.opResults(operation);
            pending.insert(pending.end(), results.begin(), results.end());
        }
    }
    EventReads visited;
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        if (!visited.insert(value).second) continue;
        if (outputs.contains(value)) return true;
        for (const auto use : graph.valueUsers(value)) {
            const auto kind = graph.opKind(use.operation);
            if (use.operandIndex == 0 && isEvent(kind) && kind != sim::op::latchWritePort)
                continue;
            if (isEvent(kind) || kind == sim::op::edgeDetect ||
                operationEffect(graph, use.operation) == OpEffect::External)
                return true;
            const auto results = graph.opResults(use.operation);
            pending.insert(pending.end(), results.begin(), results.end());
        }
    }
    return false;
}

void checkEventInputActivities(const Graph& graph, const Shape& shape, const EventReads& eventReads,
                               std::vector<std::string>& issues)
{
    EventReads expected;
    const auto include = [&](ValueId value) {
        if (eventReads.contains(value)) expected.insert(value);
    };
    for (const auto& port : graph.inputPorts()) include(port.value);
    for (const auto& port : graph.inoutPorts()) include(port.in);
    if (shape.activity.eventInputs != expected)
        issues.emplace_back("Incorrect need_event input sources for Event cone");

    EventReads found;
    for (const auto& statement : shape.input) {
        const bool writes = hasContinuationCode(statement.code, "need_event_ = true;\n");
        const bool mentions = hasContinuationCode(statement.code, "need_event_ ");
        if (writes && expected.contains(statement.servedValue))
            found.insert(statement.servedValue);
        if (writes != expected.contains(statement.servedValue) || writes != mentions ||
            hasContinuationCode(statement.code, "again ")) {
            issues.emplace_back("Incorrect need_event publication in p_input");
            return;
        }
    }
    if (found != expected)
        issues.emplace_back("Incorrect need_event publication in p_input: missing input statement");
}

bool validByteInitialization(const Shape& shape)
{
    const auto slots = shape.activity.slots.size();
    std::vector<std::string> expected{"active_.fill(0xffU);"};
    const auto padded = ((slots + activityWordBits - 1) / activityWordBits) * (activityWordBits / 8);
    const auto byte = slots / 8;
    if (byte < padded && shape.activity.taskBytes.empty()) {
        const auto mask = 0xffU >> (8 - slots % 8);
        expected.push_back("active_[" + std::to_string(byte) + "] = " + std::to_string(mask) + "U;");
        for (auto b = byte + 1; b < padded; ++b)
            expected.push_back("active_[" + std::to_string(b) + "] = 0U;");
    }
    if (shape.activity.hotPlan && shape.activity.taskBytes.empty()) {
        const auto& bytes = shape.activity.hotPlan->bytes;
        for (std::size_t b = 0; b < bytes.size(); ++b) {
            if (bytes[b].ownedMask && bytes[b].liveActivity != bytes[b].ownedMask)
                expected.push_back("active_[" + std::to_string(b) + "] = " +
                                   std::to_string(bytes[b].liveActivity) + "U;");
        }
    }
    return shape.initializeBytes == expected && std::ranges::none_of(shape.initialize, [](const auto& s) {
        return s.code.find("active_[") != std::string::npos || s.code.find("active_.") != std::string::npos;
    });
}

// Independently propagate known zeros in execution order. The planner instead
// walks backwards and chooses one of several possible controlling factors.
bool validStickyEnables(const Graph& graph, const Schedule& schedule, const Shape& shape,
                        std::span<const std::size_t> owner, const Boundaries& boundaries)
{
    using shape_detail::StickyLimits;
    const auto& activity = shape.activity;
    if (activity.stickyEnable.empty()) return true;
    if (schedule.partitionMode != PartitionMode::EventTwoLayer || !activity.byteDispatch() ||
        activity.perfCounters || shape.sampling || core::detail::firrtlProvenanceEnabled()) return false;
    std::unordered_map<OperationId, const State*, OperationIdHash> states;
    for (const auto& state : schedule.states) states.emplace(state.declaration, &state);
    ValueSet outputs, decoded;
    for (const auto& family : schedule.decodeFamilies)
        if (family.rows.size() >= minDecodeRows)
            for (const auto& row : family.rows) decoded.insert(row.result);
    for (const auto& row : schedule.boundaries)
        if (activity.stickyEnable.contains(row.producer)) return false;
    for (const auto& port : graph.outputPorts()) outputs.insert(port.value);
    for (const auto& port : graph.inoutPorts()) {
        outputs.insert(port.out);
        outputs.insert(port.oe);
    }
    std::vector<std::uint64_t> stickyWords((schedule.compute.size() + activityWordBits - 1) / activityWordBits);
    for (const auto& [id, cut] : activity.stickyEnable) {
        if (id >= schedule.nodes.size() || cut.empty() || cut.size() > StickyLimits::maxAccumulatorCut ||
            std::ranges::adjacent_find(cut, std::greater_equal{}) != cut.end()) return false;
        const auto& node = schedule.nodes[id];
        const bool accumulator = shape_detail::hasAccumulator(graph, node);
        if (!accumulator && cut.size() > StickyLimits::maxCut) return false;
        const bool hasImmediateTask = std::ranges::any_of(node.members, [&](OperationId op) {
            if (graph.opKind(op) != sim::op::systemTask || isDelayedDisplay(graph, op) ||
                !graph.opResults(op).empty()) return false;
            const auto process = readAttribute<std::string>(graph, op, "procKind");
            return process != "initial" && process != "final";
        });
        if (!node.snEvent || node.snEvent->kind != EventKind::Gate || node.snEvent->detectors.size() != 1 ||
            node.decodeFamily || !node.decodeFamilies.empty()) return false;
        const auto guard = shape.privateWrites.find(id);
        if (guard != shape.privateWrites.end() &&
            (!guard->second.index.empty() || !guard->second.controls.empty())) return false;
        const auto detector = node.snEvent->detectors.front();
        if (graph.opKind(detector) != sim::op::edgeDetect) return false;
        const auto slot = activity.slots[id];
        stickyWords[slot / activityWordBits] |= std::uint64_t{1} << (slot % activityWordBits);
        ValueSet zero;
        bool allDecoded = true;
        bool ordinaryCut = cut.size() <= StickyLimits::maxCut;
        bool narrow = true;
        for (const auto index : cut) {
            if (index >= schedule.boundaries.size() || index >= shape.boundarySlots.size() ||
                !storageCell(shape.boundarySlots[index])) return false;
            const auto& row = schedule.boundaries[index];
            const auto value = row.value;
            const auto definition = graph.valueDef(value);
            narrow &= row.consumers.size() <= StickyLimits::maxFanout;
            ordinaryCut &= narrow;
            if (row.producer == id ||
                !simplify::nativeScalar(graph, value) || graph.valueWidth(value) < 1 ||
                simplify::logicConstant(graph, value) ||
                (definition && isRead(graph.opKind(definition))) ||
                std::ranges::find(row.consumers, id) == row.consumers.end() ||
                std::ranges::none_of(graph.valueUsers(value), [&](const auto& use) {
                    const auto useKind = graph.opKind(use.operation);
                    return owner[use.operation.index] == id &&
                        (use.operandIndex != 0 || !isEvent(useKind) || useKind == sim::op::latchWritePort);
                })) return false;
            if (!decoded.contains(value)) {
                allDecoded = false;
                if ((hasImmediateTask && !definition) ||
                    (definition && graph.opKind(definition) != grh::op::bitAnd &&
                     graph.opKind(definition) != grh::op::logicAnd && graph.opKind(definition) != grh::op::mux))
                    ordinaryCut = false;
            }
            zero.insert(value);
        }
        const auto off = [&](ValueId v) { return zero.contains(v) || simplify::constantZero(graph, v); };
        ValueSet suppressed;
        std::unordered_map<ValueId, OperationId, ValueIdHash> holds;
        std::unordered_set<OperationId, OperationIdHash> written, held;
        std::unordered_set<OperationId, OperationIdHash> reads;
        bool writes = false, calls = false, diagnosticsOnly = true;
        for (const auto op : node.members) {
            const auto kind = graph.opKind(op);
            const auto args = graph.opOperands(op);
            if ((isWrite(kind) || kind == sim::op::systemTask) && args.empty()) return false;
            const bool skipFire = isEvent(kind) && kind != sim::op::latchWritePort;
            for (const auto value : args.subspan(skipFire ? 1 : 0))
                if (boundaries.contains(value) && !zero.contains(value) && !simplify::logicConstant(graph, value))
                    suppressed.insert(value);
            if (isRead(kind)) {
                const auto state = stateDeclaration(graph, op);
                if (!states.contains(state)) return false;
                reads.insert(state);
            }
            if (isWrite(kind)) {
                if (calls || (kind != sim::op::registerWritePort && kind != sim::op::registerWriteMaskPort &&
                              kind != sim::op::registerWriteArrayPort && kind != sim::op::registerWriteArrayMaskPort))
                    return false;
                const auto state = states.find(stateDeclaration(graph, op));
                const auto minimum = kind == sim::op::registerWritePort ? 3u :
                                     kind == sim::op::registerWriteArrayMaskPort ? 5u : 4u;
                if (args.size() < minimum || graph.valueDef(args[0]) != detector ||
                    state == states.end() || !state->second->nba.empty() ||
                    state->second->writers.size() != 1 || state->second->writers.front() != id)
                    return false;
                if (held.contains(state->first)) return false;
                if (!zero.contains(args[1])) {
                    if (kind != sim::op::registerWritePort || !holds.contains(args[2]) ||
                        holds.at(args[2]) != state->first || written.contains(state->first)) return false;
                    held.insert(state->first);
                }
                written.insert(state->first);
                writes = true;
                continue;
            }
            if (kind == sim::op::systemTask && !isDelayedDisplay(graph, op) && graph.opResults(op).empty()) {
                const auto process = readAttribute<std::string>(graph, op, "procKind");
                if (!isEdgeDrivenCall(graph, op) || writes || process == "initial" || process == "final" || args.size() < 2 ||
                    graph.valueDef(args[0]) != detector || !zero.contains(args[1])) return false;
                calls = true;
                const auto name = readAttribute<std::string>(graph, op, "name");
                diagnosticsOnly &= name == "fatal" || name == "error";
                continue;
            }
            if (isCall(kind) || kind == sim::op::systemFunction || kind == grh::op::systemFunction ||
                !simplify::removableLocally(graph, op))
                return false;
            const auto results = graph.opResults(op);
            for (const auto result : results) {
                if (boundaries.contains(result) || outputs.contains(result)) return false;
                if (hasImmediateTask && graph.valueUsers(result).empty()) return false;
                for (const auto use : graph.valueUsers(result))
                    if (owner[use.operation.index] != id) return false;
            }
            if (results.size() != 1 || !simplify::nativeScalar(graph, results.front())) continue;
            bool known = false;
            if (kind == grh::op::bitAnd || kind == grh::op::logicAnd)
                known = off(args[0]) || off(args[1]);
            else if (kind == grh::op::bitOr || kind == grh::op::logicOr || kind == grh::op::ne)
                known = off(args[0]) && off(args[1]);
            else if (kind == grh::op::mux)
                known = off(args[2]) && (off(args[0]) || off(args[1]));
            else if (kind == grh::op::assign || kind == grh::op::reduceOr || kind == grh::op::sliceStatic)
                known = off(args[0]);
            if (known) zero.insert(results.front());
            const auto result = results.front();
            const auto inherit = [&](ValueId input) {
                if (const auto it = holds.find(input); it != holds.end() && graph.sameValueType(input, result))
                    holds.emplace(result, it->second);
            };
            if (kind == grh::op::registerReadPort)
                holds.emplace(result, stateDeclaration(graph, op));
            else if (kind == grh::op::mux && off(args[0]))
                inherit(args[2]);
            else if (kind == grh::op::add) {
                if (off(args[0])) inherit(args[1]);
                if (off(args[1])) inherit(args[0]);
            }
        }
        const auto sources = suppressed.size() + reads.size();
        if (calls && !writes && schedule.demand && std::ranges::any_of(node.members, [&](auto task) {
            return schedule.demand->tasks.contains(task);
        })) continue;
        if (calls && !writes && (sources >= StickyLimits::largeBundle || (diagnosticsOnly && sources && narrow))) continue;
        if (writes && !calls && cut.size() == 1 && sources >= StickyLimits::largeBundle) continue;
        if (accumulator && writes && !calls && !reads.empty()) continue;
        if (!ordinaryCut || (writes == calls) ||
            sources < (allDecoded ? StickyLimits::minDecodedSources : StickyLimits::minSources))
            return false;
        const auto small = [](std::size_t n) { return n != 1 && n < StickyLimits::broadcast; };
        if (!allDecoded && sources < StickyLimits::largeBundle &&
            std::ranges::all_of(suppressed, [&](ValueId value) {
                return small(schedule.boundaries[boundaries.at(value)].consumers.size());
            }) &&
            std::ranges::all_of(reads, [&](OperationId state) { return small(states.at(state)->readers.size()); }))
            return false;
    }
    // A fixed leaf may narrow ordinary readers, but must retain all writers.
    for (const auto& [write, row] : activity.leafReaders) {
        if (activity.leafTableOffsets.contains(write) != (row.size() > inlineActivityWords)) return false;
        const auto state = states.find(stateDeclaration(graph, write));
        if (state == states.end()) return false;
        std::size_t writers = 0;
        for (const auto& mask : row) {
            if (mask.word >= stickyWords.size() || (mask.readers & stickyWords[mask.word])) return false;
            writers += std::popcount(mask.writers);
        }
        if (writers != state->second->writers.size()) return false;
        for (const auto writer : state->second->writers) {
            const auto slot = activity.slots[writer];
            if (std::ranges::none_of(row, [&](const auto& mask) {
                    return mask.word == slot / activityWordBits &&
                        (mask.writers & (std::uint64_t{1} << (slot % activityWordBits)));
                })) return false;
        }
    }
    return true;
}

bool validTaskBytes(const Schedule& schedule, const ActivityPlan& activity)
{
    const auto& parts = activity.taskBytes;
    const auto count = schedule.compute.size();
    if (!schedule.mtasks || !activity.gsimByteDispatch)
        return parts.empty() && activity.byteBySlot.empty();
    const auto padded = (count + activityWordBits - 1) / activityWordBits * (activityWordBits / 8);
    if (parts.size() < padded || activity.byteBySlot.size() != count || activity.taskEnd.size() != count)
        return false;
    // Check the dynamic publication chain independently of the scan layout.
    std::vector<bool> reached(parts.size());
    std::unordered_set<std::size_t> offsets;
    for (std::size_t b = 0; b < padded; ++b) {
        unsigned bits = 0;
        auto part = b;
        do {
            if (part >= parts.size() || reached[part]) return false;
            const auto& row = parts[part];
            if ((row.mask & bits) || row.mask > 255 || !offsets.insert(row.offset).second) return false;
            reached[part] = true;
            bits |= row.mask;
            for (auto m = row.mask; m; m &= m - 1) {
                const auto slot = b * 8 + std::countr_zero(m);
                if (slot >= count || activity.byteIndex(slot) != part) return false;
            }
            part = row.next;
        } while (part);
        const auto valid = b * 8 < count ? std::min<std::size_t>(8, count - b * 8) : 0;
        if (bits != (1u << valid) - 1u) return false;
    }
    if (offsets.size() != parts.size()) return false;
    std::unordered_set<std::size_t> lines;
    std::size_t cursor = 0;
    for (const auto& task : schedule.mtasks->tasks) {
        if (cursor != task.slotBegin || !task.slotCount || task.slotCount > count - cursor) return false;
        const auto head = parts[activity.byteIndex(cursor)].offset;
        if (head % 64) return false;
        const auto end = cursor + task.slotCount;
        for (; cursor < end; ++cursor) {
            const auto offset = parts[activity.byteIndex(cursor)].offset;
            if (activity.taskEnd[cursor] != end || offset != head + (cursor / 8 - task.slotBegin / 8))
                return false;
            if ((cursor == task.slotBegin || cursor % 8 == 0) && offset % 64 == 0 &&
                !lines.insert(offset / 64).second) return false;
        }
    }
    return cursor == count;
}

void checkActivity(const Graph& graph, const partition::Schedule& schedule, const Shape& shape,
                   const Boundaries& boundaries, std::size_t threads, std::vector<std::string>& issues)
{
    const auto& activity = shape.activity;
    const bool eventTwoLayer = schedule.partitionMode == partition::PartitionMode::EventTwoLayer;
    std::vector<std::size_t> positions(schedule.nodes.size(), partition::noNode);
    for (std::size_t slot = 0; slot < schedule.compute.size(); ++slot) {
        const auto node = schedule.compute[slot];
        if (node >= positions.size() || positions[node] != partition::noNode) {
            issues.emplace_back("Activity has no unique Compute position for every node");
            return;
        }
        positions[node] = slot;
    }
    if (schedule.compute.size() != schedule.nodes.size() || activity.slots != positions ||
        activity.values.size() != schedule.boundaries.size() ||
        activity.states.size() != schedule.states.size()) {
        issues.emplace_back("Activity rows differ from the final Compute schedule");
        return;
    }
    const auto operations = graph.operations();
    const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<std::size_t> owner(static_cast<std::size_t>(maxIndex) + 1, partition::noNode);
    for (const auto node : schedule.compute)
        for (const auto op : schedule.nodes[node].members)
            owner[op.index] = node;
    if (activity.gsimByteDispatch && !validByteInitialization(shape))
        issues.emplace_back("Incorrect initial byte activity for Compute slots");
    if (!validTaskBytes(schedule, activity)) {
        issues.emplace_back("Invalid task activity storage, byte ownership or notification chain");
        return;
    }
    if (!validStickyEnables(graph, schedule, shape, owner, boundaries)) {
        issues.emplace_back("Invalid sticky enable, sink, or leaf-reader activity");
        return;
    }

    std::unordered_set<OperationId, OperationIdHash> inEvent, eventStates;
    EventReads eventReads;
    for (const auto op : schedule.cones.event) {
        inEvent.insert(op);
        if (partition::isRead(graph.opKind(op)))
            eventStates.insert(partition::stateDeclaration(graph, op));
        if (eventTwoLayer) {
            const auto operands = graph.opOperands(op);
            eventReads.insert(operands.begin(), operands.end());
        }
    }
    std::vector<std::uint64_t> topWords;
    if (eventTwoLayer) {
        if (!activity.eventTwoLayer || !activity.preciseRoundContinuation) {
            issues.emplace_back("Event-two-layer activity requires precise continuation");
            return;
        }
        topWords.resize((schedule.compute.size() + activityWordBits - 1) / activityWordBits);
        for (std::size_t slot = 0; slot < schedule.compute.size(); ++slot) {
            const auto& event = schedule.nodes[schedule.compute[slot]].snEvent;
            if (event && event->kind == EventKind::Top)
                topWords[slot / activityWordBits] |= std::uint64_t{1} << (slot % activityWordBits);
        }
        if (activity.topWordMask != topWords) {
            issues.emplace_back("Incorrect again Top activity mask");
            return;
        }
        if (activity.observableEventPulses != eventPulsesAreObserved(graph, schedule))
            issues.emplace_back("Incorrect need_event observable event pulse confirmation");
        checkEventInputActivities(graph, shape, eventReads, issues);
    }
    const auto boundaryCount = schedule.boundaries.size();
    constexpr std::uint8_t wrongActivity = 1;
    constexpr std::uint8_t wrongNeedEvent = 2;
    std::vector<std::uint8_t> invalid(boundaryCount + schedule.states.size());
    checkRows(invalid.size(), threads, [&](std::size_t i) {
        if (i < boundaryCount) {
            const auto& boundary = schedule.boundaries[i];
            const auto& row = activity.values[i];
            if (row.fallback != noNode && row.fallback >= activity.valueFallbacks.size()) {
                invalid[i] = true;
                return;
            }
            const auto definition = graph.valueDef(boundary.value);
            if (eventTwoLayer && boundary.producer != (definition ? owner[definition.index] : noNode)) {
                invalid[i] = true;
                return;
            }
            const auto producer = boundary.producer == partition::noNode ? partition::noNode : positions[boundary.producer];
            const auto eventResample = producer != partition::noNode && !inEvent.contains(definition) &&
                (eventTwoLayer ? eventReads.contains(boundary.value) :
                    activity.preciseRoundContinuation && !activity.observableEventPulses && boundary.event);
            const auto consumersSorted = eventTwoLayer && std::ranges::is_sorted(boundary.consumers);
            std::map<std::size_t, ActivityPlan::WordMask> expected;
            for (const auto use : graph.valueUsers(boundary.value)) {
                const auto node = owner[use.operation.index];
                if (node == partition::noNode || node == boundary.producer) continue;
                const auto kind = graph.opKind(use.operation);
                if ((use.operandIndex == 0 && partition::isEvent(kind) && kind != dialect::grhsim::op::latchWritePort) ||
                    (use.operandIndex >= 2 && partition::isDelayedDisplay(graph, use.operation)))
                    continue;
                if (eventTwoLayer && !(consumersSorted ? std::ranges::binary_search(boundary.consumers, node) :
                    std::ranges::find(boundary.consumers, node) != boundary.consumers.end())) {
                    invalid[i] = true;
                    return;
                }
                if (const auto it = activity.stickyEnable.find(node); it != activity.stickyEnable.end() &&
                    !std::ranges::binary_search(it->second, i)) continue;
                const auto slot = positions[node];
                const auto word = slot / activityWordBits;
                const auto bit = std::uint64_t{1} << (slot % activityWordBits);
                auto& mask = expected[word];
                mask.word = word;
                mask.mask |= bit;
                if (activity.preciseRoundContinuation && producer != partition::noNode && slot <= producer &&
                    (!eventTwoLayer || (topWords[word] & bit) != 0))
                    mask.backward |= bit;
            }
            const auto masks = activity.valueMasks(i);
            invalid[i] = row.readsProducer || !std::ranges::equal(masks, expected | std::views::values)
                ? wrongActivity : 0;
            if (row.eventResample != eventResample)
                invalid[i] |= eventTwoLayer ? wrongNeedEvent : wrongActivity;
            if (eventTwoLayer) {
                const bool shared = row.fallback != partition::noNode;
                invalid[i] |= shared != (expected.size() > inlineActivityWords);
                if (shared) {
                    const auto& fallback = activity.valueFallbacks[row.fallback];
                    invalid[i] |= !row.words.empty() || fallback.backward !=
                        std::ranges::any_of(masks, [](const auto& word) { return word.backward != 0; });
                }
            }
            return;
        }
        const auto index = i - boundaryCount;
        const auto& row = activity.states[index];
        const auto& state = schedule.states[index];
        if (row.begin > activity.stateWords.size() || row.count > activity.stateWords.size() - row.begin) {
            invalid[i] = true;
            return;
        }
        std::map<std::size_t, std::pair<std::uint64_t, std::uint64_t>> expected;
        for (const auto reader : state.readers) {
            if (activity.stickyEnable.contains(reader)) continue;
            const auto slot = positions[reader];
            expected[slot / activityWordBits].first |= std::uint64_t{1} << (slot % activityWordBits);
        }
        for (const auto writer : state.writers) {
            const auto slot = positions[writer];
            expected[slot / activityWordBits].second |= std::uint64_t{1} << (slot % activityWordBits);
        }
        const auto masks = activity.stateMasks(index);
        if (row.eventResample != (activity.preciseRoundContinuation && eventStates.contains(state.declaration)))
            invalid[i] |= eventTwoLayer ? wrongNeedEvent : wrongActivity;
        if (masks.size() != expected.size()) {
            invalid[i] |= wrongActivity;
            return;
        }
        auto want = expected.begin();
        for (const auto& word : masks) {
            const auto [readers, writers] = want->second;
            if (word.word != want->first || word.readers != readers || word.writers != writers) {
                invalid[i] |= wrongActivity;
                return;
            }
            ++want;
            const auto effReaders = activity.hotPlan
                ? activity.effectiveWordMask({word.word, readers, 0}).mask
                : readers;
            if (eventTwoLayer && !state.nba.empty() && activity.stateMask(word, partition::noNode) !=
                ActivityPlan::WordMask{word.word, effReaders | writers, (effReaders | writers) & topWords[word.word]}) {
                invalid[i] |= wrongActivity;
                return;
            }
            for (const auto writer : state.writers) {
                const auto publisher = positions[writer];
                const auto first = word.word * activityWordBits;
                auto targets = effReaders | writers;
                if (publisher >= first && publisher - first < activityWordBits)
                    targets = effReaders | (writers & ~(std::uint64_t{1} << (publisher - first)));
                std::uint64_t backward = 0;
                if (publisher >= first) {
                    const auto count = std::min(activityWordBits, publisher - first + 1);
                    backward = targets & (UINT64_MAX >> (activityWordBits - count));
                    if (eventTwoLayer) backward &= topWords[word.word];
                }
                if (activity.stateMask(word, publisher) != ActivityPlan::WordMask{word.word, targets, backward}) {
                    invalid[i] |= wrongActivity;
                    return;
                }
            }
        }
        if (eventTwoLayer && row.tableBegin != noNode) {
            const auto tableMatches = [&](std::size_t publisher) {
                const auto writerWord = publisher / activityWordBits;
                std::uint64_t keep = UINT64_MAX;
                std::uint64_t sameWordAgain = 0;
                std::optional<std::size_t> end;
                for (std::size_t j = 0; j < masks.size(); ++j) {
                    const auto& word = masks[j];
                    const auto again = activity.stateMask(word, publisher).backward;
                    if (again != 0) end = row.tableBegin + 2 * (j + 1);
                    if (publisher != noNode && word.word == writerWord) {
                        keep = ~(std::uint64_t{1} << (publisher % activityWordBits)) | word.readers;
                        sameWordAgain = again;
                    }
                }
                const auto actual = skeleton_detail::planStateTableChange(activity, index, publisher);
                return actual.keepMask == keep && actual.backwardMask == sameWordAgain && actual.backwardEnd == end;
            };
            if ((!state.nba.empty() && !tableMatches(noNode)) ||
                std::ranges::any_of(state.writers, [&](auto writer) { return !tableMatches(positions[writer]); }))
                invalid[i] |= wrongActivity;
        }
    });
    for (std::size_t i = 0; i < invalid.size(); ++i) {
        if (!invalid[i]) continue;
        const auto name = i < boundaryCount
            ? graph.valueDisplayName(schedule.boundaries[i].value)
            : graph.operationDisplayName(schedule.states[i - boundaryCount].declaration);
        if (invalid[i] & wrongActivity)
            issues.emplace_back((eventTwoLayer ? "Incorrect again/activity mask for " :
                                                  "Incorrect forward/backward activity for ") + name);
        if (invalid[i] & wrongNeedEvent)
            issues.emplace_back("Incorrect need_event activity source for " + name);
    }
    if (!eventTwoLayer) return;

    std::size_t wordBegin = 0;
    std::size_t tableBegin = 0;
    for (const auto& row : activity.states) {
        const auto shared = row.count > inlineActivityWords;
        if (row.begin != wordBegin || row.tableBegin != (shared ? tableBegin : partition::noNode)) {
            issues.emplace_back("Incorrect state activity table offsets");
            return;
        }
        wordBegin += row.count;
        if (shared) tableBegin += 2 * row.count;
    }
    std::map<std::size_t, core::OperationId> leafRows;
    for (const auto op : activity.leafTables) {
        const auto it = activity.leafReaders.find(op);
        if (it == activity.leafReaders.end() || it->second.size() <= emit::inlineActivityWords ||
            !activity.leafTableOffsets.contains(op) || activity.leafTableOffsets.at(op) != tableBegin) {
            issues.emplace_back("Incorrect leaf activity table offset");
            return;
        }
        leafRows.emplace(tableBegin, op);
        tableBegin += 2 * it->second.size();
    }
    for (const auto& [op, offset] : activity.leafTableOffsets) {
        const auto it = activity.leafReaders.find(op);
        if (!leafRows.contains(offset) || it == activity.leafReaders.end() ||
            !std::ranges::equal(it->second, activity.leafReaders.at(leafRows.at(offset)),
                [](const auto& a, const auto& b) {
                    return a.word == b.word && (a.readers | a.writers) == (b.readers | b.writers);
                })) {
            issues.emplace_back("Incorrect shared leaf activity masks");
            return;
        }
    }
    if (wordBegin != activity.stateWords.size() || tableBegin != activity.stateTableEntries)
        issues.emplace_back("Incorrect state activity table coverage");

    auto compareRows = [](std::span<const ActivityPlan::WordMask> left,
                          std::span<const ActivityPlan::WordMask> right) {
        return std::ranges::lexicographical_compare(left, right, [](const auto& a, const auto& b) {
            return std::tie(a.word, a.mask, a.backward) < std::tie(b.word, b.mask, b.backward);
        });
    };
    std::map<std::span<const ActivityPlan::WordMask>, std::size_t, decltype(compareRows)> sharedRows(compareRows);
    for (const auto& row : activity.values) {
        if (row.fallback == partition::noNode || row.fallback >= activity.valueFallbacks.size()) continue;
        const auto entry = sharedRows.try_emplace(activity.valueFallbacks[row.fallback].words,
                                                  sharedRows.size()).first;
        if (row.fallback != entry->second) {
            issues.emplace_back("Incorrect value activity table row deduplication");
            return;
        }
    }
    if (sharedRows.size() != activity.valueFallbacks.size())
        issues.emplace_back("Incorrect value activity table coverage");
}

template <typename Check>
bool checkActivitySites(std::span<const Statement> statements, Check check)
{
    for (std::size_t first = 0; first < statements.size();) {
        const auto& statement = statements[first];
        auto end = first + 1;
        if (statement.operation) {
            while (end < statements.size() && statements[end].operation == statement.operation) ++end;
        }
        const auto code = statements.subspan(first, end - first);
        if (!check(code, statement.operation, statement.additionalOperations)) return false;
        first = end;
    }
    return true;
}

bool hasActivityCode(std::span<const Statement> statements, std::string_view code)
{
    return code.empty() || std::ranges::any_of(statements, [code](const auto& statement) {
        return statement.code.find(code) != std::string::npos;
    });
}

bool hasContinuationCode(std::span<const Statement> statements, std::string_view assignment)
{
    return std::ranges::any_of(statements, [&](const auto& statement) {
        return hasContinuationCode(statement.code, assignment);
    });
}

bool mentionsEventFlag(const auto& code)
{
    return hasContinuationCode(code, "need_event_ ") ||
           hasContinuationCode(code, "Sync::setFlag(need_event_);") ||
           hasContinuationCode(code, "Sync::orFlag(need_event_, ");
}

// A complete nested guard with the right predicate is insufficient. The
// private epilogue is inserted immediately before the last closing brace.
bool stickyTailGuard(std::span<const Statement> body, std::size_t flush, std::string_view opening)
{
    if (body.empty() || flush != body.size() - 1 || body.back().code != "}\n") return false;
    std::size_t depth = 0;
    for (const auto& statement : body.first(flush) | std::views::reverse) {
        const auto& code = statement.code;
        for (auto i = code.size(); i > 0; --i) {
            if (code[i - 1] == '}') ++depth;
            if (code[i - 1] != '{') continue;
            if (!depth) return i + 1 == opening.size() && code.starts_with(opening);
            --depth;
        }
    }
    return false;
}

void checkEventActivityPublications(const Graph& graph, const Schedule& schedule, const Shape& shape,
                                    const Boundaries& boundaries, std::size_t threads, std::vector<std::string>& issues)
{
    const auto nodeCount = schedule.nodes.size();
    const auto& activity = shape.activity;
    if (!activity.eventTwoLayer || activity.nodePublications.size() != nodeCount ||
        shape.nodePrologues.size() != nodeCount || shape.nodeEpilogues.size() != nodeCount) {
        issues.emplace_back("Activity publication rows differ from the Event-two-layer Compute schedule");
        return;
    }

    const auto checkInactivePhase = [&](std::span<const Statement> code, const char* phase) {
        if (mentionsEventFlag(code) || hasContinuationCode(code, "again "))
            issues.emplace_back(std::string("Unexpected continuation publication in ") + phase);
    };
    checkInactivePhase(shape.event, "p_event");
    checkInactivePhase(shape.output, "p_output");
    checkInactivePhase(shape.afterOutput, "after Output");

    std::unordered_map<OperationId, std::size_t, OperationIdHash> states;
    states.reserve(schedule.states.size());
    std::vector<std::string> members(schedule.states.size());
    std::unordered_map<std::string, std::pair<std::size_t, std::size_t>> pools;
    for (auto state : storageOrder(schedule).states) {
        const auto declaration = schedule.states[state].declaration;
        states.emplace(declaration, state);
        const auto type = emit::shape_detail::privateType(grh::stateLogicalType(graph, declaration));
        const auto key = schedule.stateCut ? std::to_string(schedule.stateCut->transferOwner(state)) + ":" + type : type;
        auto& [pool, cell] = pools.try_emplace(key, pools.size(), 0).first->second;
        members[state] = emit::shape_detail::storageCellName("grh_state_", pool, cell++);
    }

    const auto elements = planElements(graph);
    ValueSet initializedConstants;
    std::unordered_set<std::string_view> clearedPools;
    for (const auto& statement : shape.initialize) {
        const std::string_view code = statement.code;
        constexpr std::string_view clear = ".fill({});\n";
        if (code.starts_with("grh_storage_") && code.ends_with(clear) &&
            !clearedPools.insert(code.substr(0, code.size() - clear.size())).second)
            issues.emplace_back("Repeated Compute storage initialization");
        const auto value = statement.servedValue;
        if (!value) continue;
        const auto found = boundaries.find(value);
        if (found == boundaries.end() || found->second >= shape.boundarySlots.size()) {
            issues.emplace_back("Invalid initialized Compute boundary");
            continue;
        }
        const auto& boundary = schedule.boundaries[found->second];
        const auto& cell = shape.boundarySlots[found->second];
        const auto bits = simplify::logicConstant(graph, value);
        if (boundary.event || boundary.output || boundary.nba || boundary.producer == noNode || !storageCell(cell) ||
            !clearedPools.contains(std::string_view(cell).substr(0, cell.find('['))) ||
            graph.valueDef(value) != statement.operation || !bits || bits->getBitWidth() > 64 ||
            statement.code != emit::shape_detail::assignment(cell, emit::shape_detail::hexWord(bits->getRawPtr()[0])) ||
            !initializedConstants.insert(value).second)
            issues.emplace_back("Incorrect constant boundary initialization");
    }
    std::vector<std::size_t> sampleActivations(nodeCount);
    constexpr std::string_view samplePrefix = "setActive(";
    constexpr std::string_view sampleSuffix = ");\n";
    for (const auto& statement : shape.input) {
        const std::string_view code = statement.code;
        if (!code.starts_with(samplePrefix) || !code.ends_with(sampleSuffix)) continue;
        const auto slot = code.substr(samplePrefix.size(), code.size() - samplePrefix.size() - sampleSuffix.size());
        std::size_t index = 0;
        const auto parsed = std::from_chars(slot.data(), slot.data() + slot.size(), index);
        if (parsed.ec != std::errc{} || parsed.ptr != slot.data() + slot.size() || index >= nodeCount) {
            issues.emplace_back("Incorrect sample activity activation in p_input");
            continue;
        }
        ++sampleActivations[index];
    }

    const auto sample = [&](OperationId operation) {
        return graph.opKind(operation) == sim::op::systemFunction &&
            grh::systemFunctionEffect(graph, operation) == "sample";
    };
    const auto eventDriven = [&](OperationId operation) {
        return readAttribute<bool>(graph, operation, "eventDriven").value_or(false);
    };
    const auto reactivate = [&](OperationId operation) {
        return isCall(graph.opKind(operation)) && eventDriven(operation) &&
            readAttribute<std::string>(graph, operation, "procKind") != "initial";
    };
    constexpr std::uint8_t wrongPublication = 1;
    constexpr std::uint8_t wrongNeedEvent = 2;
    constexpr std::uint8_t wrongControls = 4;
    std::vector<std::uint8_t> invalid(nodeCount + schedule.states.size());
    checkRows(invalid.size(), threads, [&](std::size_t node) {
        if (node >= nodeCount) {
            const auto state = node - nodeCount;
            if (!schedule.states[state].nba.empty()) {
                const auto notify = activity.stateChanged(state, noNode);
                if (!checkActivitySites(shape.nba[state], [&](auto code, OperationId operation, auto extra) {
                    const bool write = operation || !extra.empty();
                    const bool resample = write && activity.states[state].eventResample;
                    if (hasContinuationCode(code, activity.requestFlag("need_event_")) != resample ||
                        mentionsEventFlag(code) != resample)
                        invalid[node] |= wrongNeedEvent;
                    const bool again = write && hasContinuationCode(notify, "again ");
                    return hasContinuationCode(code, "again ") == again &&
                        (!write || hasActivityCode(code, notify));
                }))
                    invalid[node] |= wrongPublication;
            } else if (mentionsEventFlag(shape.nba[state]) ||
                       hasContinuationCode(shape.nba[state], "again ")) {
                invalid[node] |= wrongPublication;
            }
            return;
        }
        const auto& scheduled = schedule.nodes[node];
        const auto sticky = activity.stickyEnable.find(node);
        const auto& planned = activity.nodePublications[node];
        const auto ordered = shape_detail::planMergedWrites(graph, scheduled, shape);
        if (!shape_detail::verifyWriteControls(graph, scheduled, boundaries, shape, ordered, node)) {
            invalid[node] |= wrongControls;
            return;
        }
        std::unordered_set<OperationId, OperationIdHash> commits;
        for (const auto& [_, span] : ordered) commits.insert(scheduled.members[span.last]);
        const auto slot = activity.slots[node];
        std::unordered_set<OperationId, OperationIdHash> decoderOperations;
        bool decoderTables = false;
        for (const auto id : scheduled.decodeFamilies) {
            if (id >= schedule.decodeFamilies.size() || id >= shape.decodeFamilies.size()) {
                invalid[node] |= wrongPublication;
                return;
            }
            for (const auto& row : schedule.decodeFamilies[id].rows)
                decoderOperations.insert(row.operation);
            decoderTables |= !shape.decodeFamilies[id].words.empty();
        }

        shape_detail::PublicationPlanner planner(shape, slot);
        std::set<std::size_t> valueRows, stateRows;
        std::vector<OperationId> calls;
        const auto visitPublications = [&](OperationId operation, auto visitState, auto visitValue) {
            if (isWrite(graph.opKind(operation))) {
                const auto declaration = stateDeclaration(graph, operation);
                if (!ordered.contains(declaration) || commits.contains(operation))
                    visitState(states.at(declaration), operation);
            }
            for (const auto value : graph.opResults(operation)) {
                if (shape.stringLiterals.contains(value) || initializedConstants.contains(value)) continue;
                const auto found = boundaries.find(value);
                if (found != boundaries.end() && schedule.boundaries[found->second].producer == node)
                    visitValue(found->second);
            }
        };
        const auto includeState = [&](std::size_t state, OperationId write) {
            if (activity.transfer(state)) return;
            if (activity.states[state].tableBegin != noNode && !activity.leafReaders.contains(write)) {
                stateRows.insert(state);
                return;
            }
            planner.state(graph, write, state, commits.contains(write));
        };
        const auto includeValue = [&](std::size_t boundary) {
            const auto& row = activity.values[boundary];
            if (row.fallback != noNode) {
                if (activity.fallbackHasLiveConsumers(row.fallback)) valueRows.insert(row.fallback);
            } else {
                const auto id = schedule.boundaries[boundary].value;
                planner.value(id, graph.valueDef(id), boundary, storageType(graph, id, &elements));
            }
        };
        bool samples = false;
        for (const auto operation : scheduled.members) {
            if (!decoderOperations.empty() && decoderOperations.contains(operation)) continue;
            visitPublications(operation, includeState, includeValue);
            if (sticky == activity.stickyEnable.end() && reactivate(operation)) calls.push_back(operation);
            samples |= sample(operation);
        }
        ActivityPlan::NodePublications expected;
        planner.finish(expected);
        const auto& merged = expected.words;
        if (planned.groups != expected.groups || planned.words != merged ||
            !std::ranges::equal(planned.valueRows, valueRows) ||
            !std::ranges::equal(planned.stateRows, stateRows) || planned.reactivateSites != calls ||
            shape.nodeUsesActivityTables[node] != (decoderTables || !valueRows.empty() || !stateRows.empty()) ||
            sampleActivations[slot] != static_cast<std::size_t>(samples)) {
            invalid[node] = true;
            return;
        }

        const auto& segments = shape.nodeSegments[node];
        const bool split = !segments.ends.empty();
        const std::string frame = split ? "frame." : "";
        const auto accumulator = [slot](std::size_t word) {
            return "grh_active_mask_" + std::to_string(slot) + "_" + std::to_string(word);
        };
        const auto stateFlag = [](std::size_t state) { return "grh_state_changed_" + std::to_string(state); };
        const auto valueFlag = [](std::size_t row) { return "grh_value_changed_" + std::to_string(row); };
        std::string prologue, epilogue;
        const auto declare = [&](const std::string& field) {
            if (split) return std::ranges::count(segments.fields, field) == 1;
            prologue += field + "\n";
            return true;
        };
        for (std::size_t i = 0; i < expected.groups.size(); ++i) {
            if (!declare("std::uint8_t " + ActivityPlan::changeName(slot, i) + " = 0;")) invalid[node] = true;
            epilogue += activity.flushChange(expected, slot, i, frame);
        }
        for (const auto& word : merged) {
            const auto name = accumulator(word.word);
            const auto type = activity.byteAccumulator(word) ? "std::uint8_t " : "std::uint64_t ";
            if (!declare(type + name + " = 0;")) invalid[node] = true;
            epilogue += activity.flushAccumulator(word, frame + name, slot) + "\n";
        }
        const auto appendShared = [&](const std::string& flag, const std::string& notify) {
            if (!declare("bool " + flag + " = false;")) invalid[node] = true;
            epilogue += "if (" + frame + flag + ") {\n" + notify + "}\n";
        };
        for (const auto row : valueRows) appendShared(valueFlag(row), activity.valueTableChanged(row, slot));
        for (const auto state : stateRows) appendShared(stateFlag(state), activity.stateChanged(state, slot));
        if (sticky != activity.stickyEnable.end()) {
            const auto rearm = activity.rearm(slot);
            const auto guard = shape.privateWrites.find(node);
            std::vector<std::size_t> enables;
            if (guard == shape.privateWrites.end()) {
                enables = sticky->second;
            } else {
                // A private tail uses first-write order, not boundary order.
                for (const auto op : scheduled.members) {
                    if (!isWrite(graph.opKind(op))) continue;
                    const auto it = boundaries.find(graph.opOperands(op)[1]);
                    if (it == boundaries.end()) {
                        invalid[node] |= wrongPublication;
                        return;
                    }
                    if (std::ranges::find(enables, it->second) == enables.end()) enables.push_back(it->second);
                }
                if (!std::ranges::is_permutation(enables, sticky->second)) {
                    invalid[node] |= wrongPublication;
                    return;
                }
            }
            std::string predicate;
            for (const auto index : enables) {
                if (!predicate.empty()) predicate += " | ";
                predicate += "(" + shape.boundarySlots[index] + " != 0)";
            }
            const auto opening = "if (" + predicate + ") {\n";
            const auto& body = shape.nodes[node];
            if (guard != shape.privateWrites.end()) {
                if (!stickyTailGuard(body, guard->second.flushBeforeClose, opening))
                    invalid[node] |= wrongPublication;
                epilogue += rearm;
            } else {
                prologue.insert(0, opening + rearm);
                epilogue += "}\n";
            }
            if (std::ranges::any_of(body, [&](const auto& s) {
                return s.code.find(rearm) != std::string::npos;
            })) invalid[node] |= wrongPublication;
        }
        if (mentionsEventFlag(shape.nodeEpilogues[node]) !=
            mentionsEventFlag(epilogue))
            invalid[node] |= wrongNeedEvent;
        if (shape.nodePrologues[node] != prologue || shape.nodeEpilogues[node] != epilogue)
            invalid[node] |= wrongPublication;
        if (invalid[node]) return;

        // Reject duplicate or stray updates even in a multi-operation statement.
        std::unordered_map<std::string_view, std::string_view> frameCandidates;
        std::size_t updates = 0;
        for (const auto& statement : shape.nodes[node]) {
            const std::string_view text = statement.code;
            // A cross-segment candidate may share a frame pool with other live values.
            if (split && !ordered.empty() && !statement.operation && !statement.commitWrite) {
                const auto init = text.rfind(" = grh_state_");
                if (init != text.npos && text.ends_with("];\n")) {
                    const auto line = text.rfind('\n', init) + 1;
                    const auto name = text.substr(line, init - line);
                    if (name.starts_with("frame.grh_next_") || name.starts_with("frame.grh_locals_"))
                        frameCandidates.emplace(text.substr(init + 3, text.size() - init - 5), name);
                }
            }
            // A table loop or cell chain renders one store site for several ordered writes.
            if (!statement.additionalOperations.empty() && statement.operation &&
                isWrite(graph.opKind(statement.operation)) &&
                (text.find("for (const auto& row : write_rows)") != text.npos ||
                 text.find("auto grh_cur = cell;\n") != text.npos ||
                 text.find("for (std::size_t repeat = 0;") != text.npos)) {
                const auto flag = planner.change(statement.operation, frame);
                for (const auto op : statement.additionalOperations) {
                    if (planner.change(op, frame) != flag) invalid[node] |= wrongPublication;
                    if (!flag.empty()) ++updates;
                }
            }
            for (auto pos = text.find("grh_chg_"); pos != text.npos; pos = text.find("grh_chg_", pos + 8)) {
                const auto line = text.rfind('\n', pos) + 1;
                if (text.substr(line, pos - line) == frame) ++updates;
            }
        }
        for (const auto& group : expected.groups) {
            if (updates < group.operations.size()) {
                invalid[node] |= wrongPublication;
                return;
            }
            updates -= group.operations.size();
        }
        if (updates) invalid[node] |= wrongPublication;

        std::unordered_set<OperationId, OperationIdHash> pendingCommits;
        const auto selfBit = std::to_string(std::uint64_t{1} << (slot % activityWordBits)) + "ULL;\n";
        const auto self = activity.activityWordRegisters ? "activeWord |= " + selfBit
                                                        : "setActive(" + std::to_string(slot) + ");\n";
        if (!checkActivitySites(shape.nodes[node], [&](auto code, OperationId first, auto extra) {
            if (code.front().decodeFamily) return true;
            bool covered = true;
            bool needsEvent = false;
            bool maySetAgain = false;
            const auto checkState = [&](std::size_t state, OperationId write) {
                if (const auto* entry = activity.transfer(state)) {
                    covered &= hasActivityCode(code, entry->dirty + " |= " + entry->bit + ";") &&
                               !hasActivityCode(code, members[state] + " = ");
                    if (!entry->pending.empty()) {
                        covered &= hasActivityCode(code, entry->pending + " = ") &&
                                   hasActivityCode(code, " != " + members[state] + ")");
                    } else {
                        for (const auto& field : activity.transfers->logs.at(write))
                            if (!field.empty()) covered &= hasActivityCode(code, field + " = ");
                    }
                    return;
                }
                const auto& row = activity.states[state];
                const auto flag = planner.change(write, frame);
                const auto type = grh::stateLogicalType(graph, schedule.states[state].declaration);
                const bool commit = bool(code.front().commitWrite);
                const bool direct = row.tableBegin == noNode || activity.leafReaders.contains(write);
                const bool masked = direct && (commit ?
                    !shape.sampling && useBranchlessCommitWrite(graph, write, type, activity, state, slot,
                                                                stateRows.contains(state)) :
                    useBranchlessStateWrite(graph, write, type, activity, state, slot, stateRows.contains(state)));
                const auto& member = members[state];
                std::string_view commitBody = code.front().code;
                if (commit && split) {
                    // The first statement of a segment also declares its locals.
                    const auto declarations = commitBody.rfind("{};\n");
                    if (declarations != commitBody.npos) commitBody.remove_prefix(declarations + 4);
                }
                const auto expectedCommit = [&](const std::string& notify) {
                    const auto it = frameCandidates.find(member);
                    const auto candidate = it == frameCandidates.end() ? "grh_next_" + std::to_string(state)
                                                                       : std::string(it->second);
                    const auto store = member + " = " + candidate + ";\n";
                    const auto diff = activity.stateFilters.contains(state)
                        ? "const auto grh_diff = " + candidate + " ^ " + member + ";\n" : "";
                    if (!masked && notify.empty() && activity.preciseRoundContinuation &&
                        !activity.dynamicCounts && !activity.perfCounters) return store;
                    if (!masked)
                        return "if (" + candidate + " != " + member + ") {\n" + diff + store +
                            (activity.preciseRoundContinuation ? "" : "changed = true;\n") + notify + "}\n";
                    if (!flag.empty())
                        return flag + " |= static_cast<std::uint8_t>(" + candidate + " != " + member + ");\n" + store;
                    if (notify.empty()) return store;
                    auto body = "{\nconst auto next = " + candidate + ";\n" + diff;
                    if (activity.byteDispatch()) {
                        body += "const std::uint8_t change_bit = static_cast<std::uint8_t>(next != " + member + ");\n";
                        if (notify.find("change_mask") != notify.npos)
                            body += "const auto change_mask = -static_cast<std::uint64_t>(change_bit);\n";
                    } else {
                        body += "const auto change_mask = -static_cast<std::uint64_t>(next != " + member + ");\n";
                    }
                    return body + member + " = next;\n" + notify + "}\n";
                };
                if (!flag.empty()) {
                    if (commit)
                        covered &= commitBody == expectedCommit(flag + " |= 1U;\n");
                    else if (!type.shape.empty())
                        covered &= hasActivityCode(code, "auto& cell = grh_state_") &&
                            hasActivityCode(code, flag + " |= static_cast<std::uint8_t>(next != cell);\ncell = next;\n");
                    else
                        covered &= hasActivityCode(code, flag + " |= static_cast<std::uint8_t>(next != grh_state_");
                    return;
                }
                if (!commit && !type.shape.empty() && !shape.sampling && activity.byteDispatch() &&
                    !shape_detail::needsWriteMask(graph, write, type, true)) {
                    const auto data = graph.opOperands(write)[shape_detail::dataOperand(graph, write)];
                    const auto bytes = shape_detail::branchlessRowBytes(graph, write, type,
                        storageType(graph, data, &elements), activity, state, slot, merged);
                    if (bytes) {
                        const auto notify = direct
                            ? activity.stateChanged(state, slot, merged, frame, write, "change_mask")
                            : frame + stateFlag(state) + " |= (change_mask != 0);\n";
                        const auto args = "(destination, source, " + std::to_string(bytes) + ")";
                        const auto compare = notify.empty() ? std::string{} :
                            "const auto change_mask = -static_cast<std::uint64_t>(std::memcmp" + args + " != 0);\n";
                        covered &= hasActivityCode(code, compare + "std::memmove" + args + ";\n" + notify);
                        maySetAgain |= hasContinuationCode(notify, "again ");
                        return;
                    }
                }
                needsEvent |= direct && row.eventResample;
                const auto notify = direct
                    ? activity.stateChanged(state, slot, merged, frame, write, masked ? "change_mask" : "",
                                            masked && activity.byteDispatch() ? "change_bit" : "")
                    : frame + stateFlag(state) + " = true;\n";
                maySetAgain |= hasContinuationCode(notify, "again ");
                covered &= hasActivityCode(code, notify);
                if (masked && !notify.empty())
                    covered &= hasActivityCode(code, activity.byteDispatch() ?
                        "const std::uint8_t change_bit = static_cast<std::uint8_t>(next != " :
                        "const auto change_mask = -static_cast<std::uint64_t>(next != ");
                if (commit) covered &= commitBody == expectedCommit(notify);
            };
            const auto checkValue = [&](std::size_t boundary) {
                const auto& row = activity.values[boundary];
                const auto flag = planner.change(schedule.boundaries[boundary].value, frame);
                if (!flag.empty()) {
                    const auto& destination = shape.boundarySlots.at(boundary);
                    covered &= hasActivityCode(code, flag + " |= static_cast<std::uint8_t>(next != " +
                                               destination + ");\n" + destination + " = next;\n");
                    return;
                }
                needsEvent |= row.eventResample;
                if (row.eventResample &&
                    !hasContinuationCode(code, activity.requestFlag("need_event_", "change_mask != 0")) &&
                    !hasContinuationCode(code, activity.requestFlag("need_event_")))
                    invalid[node] |= wrongNeedEvent;
                if (row.fallback != noNode) {
                    if (!activity.fallbackHasLiveConsumers(row.fallback)) return;
                    const auto prefix = frame + valueFlag(row.fallback);
                    covered &= hasActivityCode(code, prefix + " = true;\n") ||
                        hasActivityCode(code, prefix + " |= change_mask != 0;\n");
                    return;
                }
                const auto id = schedule.boundaries[boundary].value;
                const bool scalar = shape_detail::useScalarPublication(storageType(graph, id, &elements), false);
                for (const auto& rawWord : row.words) {
                    const auto word = activity.effectiveWordMask(rawWord);
                    if (!word.mask) continue;
                    const auto notify = activity.valueFilters.contains(boundary) ?
                        activity.publishFiltered(activity.valueFilters.at(boundary), word, slot, merged, frame) :
                        activity.publishWord(word, slot, merged, frame, scalar ? "change_mask" : "",
                                                             scalar && activity.byteDispatch() ? "change_bit" : "");
                    maySetAgain |= hasContinuationCode(notify, "again ");
                    covered &= hasActivityCode(code, notify);
                }
            };
            const auto visit = [&](OperationId operation) {
                if (isWrite(graph.opKind(operation)) && ordered.contains(stateDeclaration(graph, operation))) {
                    if (commits.contains(operation)) pendingCommits.insert(operation);
                    covered &= !hasActivityCode(code, "grh_chg_") &&
                               !hasActivityCode(code, "grh_active_mask_") && !hasActivityCode(code, "active_[") &&
                               !hasActivityCode(code, "grh_state_changed_");
                } else {
                    visitPublications(operation, checkState, checkValue);
                }
                if (isCall(graph.opKind(operation))) {
                    const auto reactivates = sticky == activity.stickyEnable.end() && reactivate(operation);
                    covered &= hasActivityCode(code, self) == reactivates;
                    if (eventDriven(operation)) {
                        const auto fire = boundaries.find(graph.opOperands(operation).front());
                        if (fire == boundaries.end() || fire->second >= shape.boundarySlots.size()) {
                            covered = false;
                            return;
                        }
                        const auto pulse = "(" + shape.boundarySlots[fire->second] + " != 0)";
                        const bool immediate = graph.opKind(operation) == sim::op::systemTask &&
                            !isDelayedDisplay(graph, operation) && !shape.sampling &&
                            !core::detail::firrtlProvenanceEnabled();
                        const auto guard = immediate ?
                            "if (__builtin_expect(static_cast<bool>(" + pulse + ") & static_cast<bool>(" :
                            "if (" + pulse + " && ";
                        covered &= std::ranges::any_of(code, [&](const Statement& statement) {
                            const auto start = statement.code.find(guard);
                            return start != std::string::npos && (start == 0 || statement.code[start - 1] == '\n') &&
                                (!reactivates || statement.code.ends_with(self + "}\n"));
                        });
                    }
                }
                if (sample(operation)) {
                    const auto epoch = "grh_sample_" + std::to_string(operation.index);
                    covered &= hasActivityCode(code, "if (" + epoch + " != runtime_.evaluationCount()) {\n" +
                        epoch + " = runtime_.evaluationCount();\n");
                }
            };
            if (const auto write = code.front().commitWrite) {
                if (first || !extra.empty() || !pendingCommits.erase(write) || !commits.erase(write)) return false;
                if (!segments.callGuards.empty()) {
                    const auto index = static_cast<std::size_t>(code.data() - shape.nodes[node].data());
                    const auto segment = std::ranges::upper_bound(segments.ends, index) - segments.ends.begin();
                    if (segment >= segments.callGuards.size() || !segments.callGuards[segment].empty()) return false;
                }
                const auto state = states.at(stateDeclaration(graph, write));
                checkState(state, write);
            }
            if (first) visit(first);
            for (const auto operation : extra) visit(operation);
            if (mentionsEventFlag(code) != needsEvent)
                invalid[node] |= wrongNeedEvent;
            return covered && hasContinuationCode(code, "again ") == maySetAgain;
        }) || !commits.empty())
            invalid[node] |= wrongPublication;
    });
    for (std::size_t i = 0; i < invalid.size(); ++i) {
        if (!invalid[i]) continue;
        const auto site = i < nodeCount ? "Compute node " + std::to_string(i) :
            "NBA state " + graph.operationDisplayName(schedule.states[i - nodeCount].declaration);
        if (invalid[i] & wrongPublication)
            issues.emplace_back("Incorrect activity publications for " + site);
        if (invalid[i] & wrongNeedEvent)
            issues.emplace_back("Incorrect need_event publication for " + site);
        if (invalid[i] & wrongControls)
            issues.emplace_back("Incorrect invariant write controls for " + site);
    }
}

bool checkDecoderLookup(const DecodeFamily& family, const emit::DecodeShape& layout)
{
    using Lookup = emit::DecodeShape::Lookup;
    const auto& rows = family.rows;
    if (rows.empty() || layout.first != rows.front().constant ||
        layout.span != rows.back().constant - layout.first ||
        std::ranges::adjacent_find(rows, std::greater_equal{}, &DecodeRow::constant) != rows.end())
        return false;
    if (shape_detail::useDecoderSlots(layout.span, rows.size())) {
        if (!layout.branches.empty() || layout.multiplier) return false;
        if (layout.span + 1 == rows.size())
            return layout.lookup == Lookup::Offset && layout.slots.empty();
        if (layout.lookup != Lookup::SlotTable || layout.slots.size() != layout.span + 1) return false;
        std::size_t row = 0;
        for (std::size_t offset = 0; offset < layout.slots.size(); ++offset) {
            const bool match = row < rows.size() && rows[row].constant - layout.first == offset;
            if (layout.slots[offset] != (match ? ++row : 0)) return false;
        }
        return row == rows.size();
    }
    std::vector<std::uint32_t> slots;
    const auto factor = shape_detail::hashDecoderRows(rows, slots);
    if (layout.multiplier != factor) return false;
    if (factor) return layout.lookup == Lookup::HashedSlots && layout.branches.empty() && layout.slots == slots;
    const auto leafBase = rows.size() - 1;
    if (layout.lookup != Lookup::SparseTree || !layout.slots.empty() || layout.branches.size() != leafBase)
        return false;
    std::vector<bool> visited(leafBase);
    const auto visit = [&](const auto& self, std::size_t branch, std::size_t first, std::size_t end) -> bool {
        if (end - first == 1) return branch == leafBase + first;
        if (branch >= leafBase || visited[branch]) return false;
        visited[branch] = true;
        const auto& entry = layout.branches[branch];
        const auto bit = std::bit_floor(rows[first].constant ^ rows[end - 1].constant);
        if (entry.bit != bit || bit == 0) return false;
        const auto middle = std::partition_point(rows.begin() + first, rows.begin() + end, [&](const auto& row) {
            return (row.constant & bit) == 0;
        }) - rows.begin();
        return self(self, entry.zero, first, middle) && self(self, entry.one, middle, end);
    };
    return visit(visit, 0, 0, rows.size());
}

std::size_t decoderPoolSize(const Shape& shape, std::string_view pool)
{
    constexpr std::string_view prefix = "std::array<std::uint8_t, ";
    const auto suffix = "> " + std::string(pool) + "{};";
    const auto member = std::ranges::find_if(shape.members, [&](std::string_view field) {
        return field.starts_with(prefix) && field.ends_with(suffix);
    });
    if (member == shape.members.end()) return 0;
    const auto count = std::string_view(*member).substr(prefix.size(), member->size() - prefix.size() - suffix.size());
    std::size_t size = 0;
    const auto parsed = std::from_chars(count.data(), count.data() + count.size(), size);
    return parsed.ec == std::errc{} && parsed.ptr == count.data() + count.size() ? size : 0;
}

bool checkDecoderBody(const Shape& shape, const DecodeFamily& family, const emit::DecodeShape& layout, std::size_t id,
                      const Statement& statement)
{
    const std::string_view code = statement.code;
    const auto store = layout.resultPool + "[" + std::to_string(layout.resultBase) + " + row] = value;\n";
    const std::string pair = "if (previous != 0) publish(previous - 1, 0);\n"
                             "if (selected != 0) publish(selected - 1, 1);\n";
    if (!hasContinuationCode(code, "const auto input = static_cast<std::uint64_t>(" + layout.input + ");\n") ||
        !hasContinuationCode(code, "auto& previous = grh_decode_selected_[" + std::to_string(id) + "];\n") ||
        !hasContinuationCode(code, "if (previous != selected) {\n") ||
        !hasContinuationCode(code, store))
        return false;
    const auto& activity = shape.activity;
    if (layout.node >= activity.slots.size()) return false;
    const auto slot = activity.slots[layout.node];
    const auto word = slot / activityWordBits;
    const auto localTarget = [word](const auto& entry) { return entry.word == word; };
    const bool local = activity.activityWordRegisters && std::ranges::any_of(layout.words, localTarget);
    const bool external = !layout.words.empty() && (!local || !std::ranges::all_of(layout.words, localTarget));
    const bool backward = std::ranges::any_of(layout.words, [](const auto& entry) { return entry.backward != 0; });
    const bool resample = std::ranges::any_of(layout.rows, &emit::DecodeShape::Row::eventResample);
    const auto localPublication = backward ? "again |= activateBackwardInWord(activeWord, word.mask, word.backward);\n"
                                           : "activeWord |= word.mask;\n";
    const auto externalPublication = activity.gsimByteDispatch
        ? activity.markDecoderActive(layout.words, slot)
        : backward ? "again |= activateBackward(word.index, word.mask, word.backward);\n"
                   : activity.markActive("word.index", "word.mask") + "\n";
    constexpr auto common = "for (const auto& word : readers) {\n";
    if (hasContinuationCode(code, common)) {
        // A single wake after the two stores is legal only for identical,
        // forward-only rows without counters or public output effects.
        if (code.find(common) != code.rfind(common) ||
            !activity.gsimByteDispatch || activity.dynamicCounts || backward || resample ||
            layout.rows.empty() || layout.rows.size() != family.rows.size())
            return false;
        const auto count = layout.rows.front().wordEnd;
        const std::span<const ActivityPlan::WordMask> words = layout.words;
        if (!count || count > words.size()) return false;
        std::size_t offset = 0;
        for (std::size_t i = 0; i < layout.rows.size(); ++i) {
            const auto result = family.rows[i].result;
            if (count > words.size() - offset || layout.rows[i].wordEnd != offset + count ||
                !std::ranges::equal(words.first(count), words.subspan(offset, count)) ||
                (!activity.outputDefinitions.contains(result) && activity.hasOutputDirty(result)) ||
                std::ranges::find(shape.outputPorts, result, &Shape::OutputPort::value) != shape.outputPorts.end())
                return false;
            offset += count;
        }
        std::string table = "static constexpr ActivityWord readers[] = {\n";
        for (const auto& entry : words.first(count))
            table += "{" + std::to_string(entry.word) + ", " + emit::shape_detail::hexWord(entry.mask) + "},\n";
        if (offset != words.size() || !hasContinuationCode(code, table + "};\n") ||
            !hasContinuationCode(code, store + "};\n" + pair + common +
                                      externalPublication + "}\nprevious = selected;\n"))
            return false;
    } else if (!hasContinuationCode(code, pair + "previous = selected;\n")) {
        return false;
    }
    if (activity.gsimByteDispatch)
        return hasContinuationCode(code, externalPublication) == !layout.words.empty() &&
            mentionsEventFlag(code) == resample &&
            hasContinuationCode(code, activity.requestFlag("need_event_", "resample[row]")) == resample &&
            hasContinuationCode(code, "grh_count_changed = true;\n") == activity.dynamicCounts;
    return hasContinuationCode(code, localPublication) == local &&
        hasContinuationCode(code, externalPublication) == external &&
        hasContinuationCode(code, "again ") == backward &&
        mentionsEventFlag(code) == resample &&
        hasContinuationCode(code, activity.requestFlag("need_event_", "resample[row]")) == resample &&
        hasContinuationCode(code, "grh_count_changed = true;\n") == activity.dynamicCounts &&
        (!local || !external || hasContinuationCode(code, "if (word.index == " + std::to_string(word) + ") {\n"));
}

void checkDecoderStatements(const Graph& graph, const Schedule& schedule, const Shape& shape,
                            std::vector<std::string>& issues)
{
    const auto selection = "std::array<std::size_t, " + std::to_string(schedule.decodeFamilies.size()) +
        "> grh_decode_selected_{};";
    if (std::ranges::count(shape.members, selection) != 1 ||
        std::ranges::count(shape.initialize, "grh_decode_selected_ = {};\n", &Statement::code) != 1)
        issues.emplace_back("Invalid decoder selection storage");
    std::vector<bool> seen(schedule.decodeFamilies.size());
    for (NodeId node = 0; node < shape.nodes.size(); ++node) {
        const auto& members = schedule.nodes[node].members;
        const auto& statements = shape.nodes[node];
        if (schedule.nodes[node].decodeFamilies.empty()) {
            if (std::ranges::any_of(statements, [](const auto& statement) { return statement.decodeFamily.has_value(); }))
                issues.emplace_back("Unexpected decoder statement in Compute node " + std::to_string(node));
            continue;
        }
        std::unordered_map<OperationId, std::size_t, OperationIdHash> positions;
        for (std::size_t i = 0; i < statements.size(); ++i) {
            positions.try_emplace(statements[i].operation, i);
            for (const auto op : statements[i].additionalOperations)
                positions.try_emplace(op, i);
        }
        for (std::size_t i = 0; i < statements.size(); ++i) {
            const auto& statement = statements[i];
            if (!statement.decodeFamily) continue;
            const auto id = *statement.decodeFamily;
            const auto label = " for decoder family " + std::to_string(id) + " in Compute node " + std::to_string(node);
            if (id >= seen.size() || seen[id] || shape.decodeFamilies[id].node != node ||
                std::ranges::find(schedule.nodes[node].decodeFamilies, id) == schedule.nodes[node].decodeFamilies.end()) {
                issues.emplace_back("Unexpected or duplicate statement" + label);
                continue;
            }
            seen[id] = true;
            const auto& family = schedule.decodeFamilies[id];
            if (!checkDecoderBody(shape, family, shape.decodeFamilies[id], id, statement))
                issues.emplace_back("Invalid selection, storage or activity code" + label);

            const auto source = graph.valueDef(family.input);
            if (source && std::ranges::find(members, source) != members.end()) {
                const auto producer = positions.find(source);
                if (producer == positions.end() || producer->second >= i)
                    issues.emplace_back("Decoder input must be produced before its lookup" + label);
            }
            bool complete = family.rows.size() == 1 + statement.additionalOperations.size();
            for (const auto& row : family.rows) {
                const auto position = positions.find(row.operation);
                complete &= position != positions.end() && position->second == i;
                for (const auto& use : graph.valueUsers(row.result)) {
                    const auto consumer = positions.find(use.operation);
                    if (consumer != positions.end() && consumer->second <= i)
                        issues.emplace_back("Decoder lookup must precede its in-box consumers" + label);
                }
            }
            if (!complete) issues.emplace_back("Incomplete decoder operation coverage" + label);
        }
    }
    for (std::size_t id = 0; id < seen.size(); ++id)
        if (!seen[id]) issues.emplace_back("Missing statement for decoder family " + std::to_string(id));
}

void checkDecoders(const Graph& graph, const partition::Schedule& schedule, const Shape& shape,
                   std::vector<std::string>& issues)
{
    if (shape.decodeFamilies.size() != schedule.decodeFamilies.size()) {
        issues.emplace_back("Shape decoder family count differs from the schedule");
        return;
    }
    if (shape.decodeFamilies.empty()) return;
    const bool eventTwoLayer = schedule.partitionMode == PartitionMode::EventTwoLayer;
    if (eventTwoLayer) checkDecoderStatements(graph, schedule, shape, issues);
    std::unordered_map<ValueId, std::size_t, ValueIdHash> boundaries;
    for (const auto& family : schedule.decodeFamilies)
        for (const auto& row : family.rows)
            boundaries.emplace(row.result, partition::noNode);
    for (std::size_t i = 0; i < schedule.boundaries.size(); ++i)
        if (const auto found = boundaries.find(schedule.boundaries[i].value); found != boundaries.end())
            found->second = i;
    std::map<std::string_view, std::vector<std::pair<std::size_t, std::size_t>>> pools;
    for (std::size_t id = 0; id < shape.decodeFamilies.size(); ++id) {
        const auto& layout = shape.decodeFamilies[id];
        const auto& family = schedule.decodeFamilies[id];
        const auto owns = [&] {
            if (layout.node >= schedule.nodes.size()) return false;
            const auto& node = schedule.nodes[layout.node];
            if (eventTwoLayer)
                return !node.decodeFamily && std::ranges::find(node.decodeFamilies, id) != node.decodeFamilies.end() &&
                    shape.nodeDispatchStatements[layout.node] >= node.decodeFamilies.size();
            return node.decodeFamily == id && shape.nodes[layout.node].size() == 1 &&
                shape.nodeDispatchStatements[layout.node] == 1 &&
                (shape.nodeUsesActivityTables[layout.node] != 0) == !layout.words.empty();
        };
        if (!owns() || layout.input.empty() || layout.resultPool.empty() || layout.rows.size() != family.rows.size()) {
            issues.emplace_back("Incomplete decoder shape for family " + std::to_string(id));
            continue;
        }
        if (eventTwoLayer) {
            const auto cells = decoderPoolSize(shape, layout.resultPool);
            if (layout.resultBase >= cells || layout.rows.size() > cells - layout.resultBase) {
                issues.emplace_back("Decoder result range has no persistent std::uint8_t pool for family " +
                                    std::to_string(id));
                continue;
            }
            if (!checkDecoderLookup(family, layout))
                issues.emplace_back("Invalid lookup shape for decoder family " + std::to_string(id));
        }
        pools[layout.resultPool].emplace_back(layout.resultBase, layout.resultBase + layout.rows.size());
        std::size_t begin = 0;
        for (std::size_t row = 0; row < layout.rows.size(); ++row) {
            const auto& result = layout.rows[row];
            const auto boundary = boundaries.at(family.rows[row].result);
            std::vector<ActivityPlan::WordMask> expected;
            if (boundary != partition::noNode) {
                for (const auto& rawMask : shape.activity.valueMasks(boundary)) {
                    const auto eff = shape.activity.effectiveWordMask(rawMask);
                    if (eff.mask) expected.push_back(eff);
                }
            }
            const bool resample = boundary != partition::noNode && shape.activity.values[boundary].eventResample;
            const bool wrongBoundarySlot = eventTwoLayer && boundary != noNode &&
                (boundary >= shape.boundarySlots.size() || shape.boundarySlots[boundary] !=
                    layout.resultPool + "[" + std::to_string(result.resultSlot) + "]");
            if (wrongBoundarySlot || result.resultSlot != layout.resultBase + row || result.wordEnd < begin ||
                result.wordEnd > layout.words.size() || result.eventResample != resample ||
                !std::ranges::equal(expected, std::span(layout.words).subspan(begin, result.wordEnd - begin))) {
                issues.emplace_back("Decoder result or activity mismatch in family " + std::to_string(id));
                break;
            }
            begin = result.wordEnd;
        }
        if (begin != layout.words.size())
            issues.emplace_back("Unexpected decoder activity entries in family " + std::to_string(id));
    }
    for (auto& [pool, ranges] : pools) {
        std::ranges::sort(ranges);
        for (std::size_t i = 1; i < ranges.size(); ++i)
            if (ranges[i - 1].second > ranges[i].first)
                issues.emplace_back("Decoder result slots overlap in " + std::string(pool));
    }
}

void checkOutputPorts(const Graph& graph, const partition::Schedule& schedule, const Shape& shape,
                      std::vector<std::string>& issues)
{
    if (!schedule.cones.activityDrivenOutputs) {
        if (!shape.outputPorts.empty() || shape.deferredOutputs)
            issues.emplace_back("Legacy output shape has activity-driven port bindings");
        if (schedule.partitionMode == partition::PartitionMode::EventTwoLayer) {
            if (!shape.outputPorts.empty() || shape.deferredOutputs)
                issues.emplace_back("Event-two-layer requires output publication after convergence");
            std::vector<std::pair<std::string, ValueId>> expected;
            expected.reserve(graph.outputPorts().size() + graph.inoutPorts().size() * 2);
            for (const auto& port : graph.outputPorts())
                expected.emplace_back(port.name, port.value);
            for (const auto& port : graph.inoutPorts()) {
                expected.emplace_back(port.name + "_out", port.out);
                expected.emplace_back(port.name + "_oe", port.oe);
            }
            if (shape.afterOutput.size() != expected.size()) {
                issues.emplace_back("Event-two-layer afterOutput count differs from top-level ports");
                return;
            }
            const auto identifier = [](std::string_view text) {
                std::string name;
                for (const unsigned char ch : text)
                    name += std::isalnum(ch) || ch == '_' ? static_cast<char>(ch) : '_';
                if (name.empty() || std::isdigit(static_cast<unsigned char>(name.front())))
                    name.insert(0, "n_");
                return name;
            };
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto& [port, value] = expected[i];
                const auto& statement = shape.afterOutput[i];
                const auto member = "model_." + identifier(port);
                const auto assignment = graph.valueShape(value).empty()
                    ? member + " = " : member + "[";
                if (statement.servedValue != value || statement.code.empty() ||
                    statement.code.find(assignment) == std::string::npos ||
                    (!graph.valueShape(value).empty() && statement.code.find("] = ") == std::string::npos))
                    issues.emplace_back("Event-two-layer afterOutput binding differs for port " + port);
            }
            const auto checkBlocks = [&](std::span<const std::size_t> ends,
                                         std::size_t statements, std::string_view cone) {
                if ((ends.empty() && statements != 0) ||
                    (!ends.empty() && (ends.back() != statements || ends.front() == 0 ||
                     std::ranges::adjacent_find(ends, std::greater_equal{}) != ends.end())))
                    issues.emplace_back("Event-two-layer " + std::string(cone) +
                                        " block boundaries differ from its statements");
            };
            checkBlocks(shape.outputBlockEnds, shape.output.size(), "Output");
            checkBlocks(shape.eventBlockEnds, shape.event.size(), "Event");
        }
        return;
    }
    if (!shape.output.empty() || !shape.outputBlockEnds.empty())
        issues.emplace_back("Activity-driven output shape contains an Output cone");
    const bool expectsDeferredPublication = shape.deferredOutputs && !shape.outputPorts.empty();
    if (expectsDeferredPublication != !shape.afterOutput.empty())
        issues.emplace_back("Activity-driven output shape has inconsistent deferred publication");
    if (shape.outputPorts.size() != graph.outputPorts().size() + 2 * graph.inoutPorts().size()) {
        issues.emplace_back("Activity-driven port binding count differs from the graph");
        return;
    }

    using Source = Shape::OutputPort::Source;
    std::unordered_set<ValueId, ValueIdHash> inputs, published, direct;
    for (const auto& port : graph.inputPorts()) inputs.insert(port.value);
    for (const auto& port : graph.inoutPorts()) inputs.insert(port.in);
    for (const auto& boundary : schedule.boundaries)
        if (boundary.output && boundary.producer != partition::noNode) published.insert(boundary.value);
    std::unordered_set<std::string_view> members;
    std::size_t index = 0;
    const auto checkPort = [&](std::string_view name, ValueId value) {
        const auto& binding = shape.outputPorts[index++];
        const auto def = graph.valueDef(value);
        const auto owner = schedule.cones.operations.find(def);
        const bool compute = owner != schedule.cones.operations.end() && owner->second == partition::Cone::Compute &&
            published.contains(value);
        const bool event = owner != schedule.cones.operations.end() && owner->second == partition::Cone::Event;
        const bool source = binding.source == Source::Compute ? compute
            : binding.source == Source::Event ? event : !def && inputs.contains(value);
        if (binding.value != value || !binding.member.starts_with("model_.") ||
            binding.member.size() == std::string_view("model_.").size() ||
            !members.insert(binding.member).second || !source ||
            (binding.direct && (shape.deferredOutputs || !direct.insert(value).second))) {
            issues.emplace_back("Invalid activity-driven binding for output port " + std::string(name));
        }
    };
    for (const auto& port : graph.outputPorts()) checkPort(port.name, port.value);
    for (const auto& port : graph.inoutPorts()) {
        checkPort(port.name + "_out", port.out);
        checkPort(port.name + "_oe", port.oe);
    }
}

} // namespace

std::vector<std::string> verifyLocalPlan(const Graph& graph, const partition::Schedule& schedule,
                                        const partition::LocalPlan& plan, std::size_t threads)
{
    if (plan.nodes.size() != schedule.nodes.size())
        return {"Stage-three local plan has the wrong node count"};
    std::vector<std::string> errors;
    if (schedule.partitionMode == PartitionMode::EventTwoLayer) {
        for (NodeId id = 0; id < schedule.nodes.size(); ++id) {
            const auto& node = schedule.nodes[id];
            if (node.decodeFamilies.empty()) continue;
            const auto label = " in node " + std::to_string(id);
            const auto& local = plan.nodes[id];
            if (local.members.size() != node.members.size()) {
                errors.push_back("Invalid decoder local member coverage" + label);
                continue;
            }
            std::unordered_map<OperationId, std::size_t, OperationIdHash> positions;
            for (std::size_t i = 0; i < node.members.size(); ++i)
                positions.emplace(node.members[i], i);
            for (const auto familyId : node.decodeFamilies) {
                if (familyId >= schedule.decodeFamilies.size()) {
                    errors.push_back("Invalid decoder local family reference" + label);
                    return errors;
                }
                const auto& family = schedule.decodeFamilies[familyId];
                if (local.aliases.contains(family.input) || (local.guards && local.guards->deferred.contains(family.input)))
                    errors.push_back("Local rewrite changes a decoder input" + label);
                for (const auto& row : family.rows) {
                    const auto member = positions.find(row.operation);
                    if (member == positions.end() || local.members[member->second] != LocalMember{} ||
                        local.aliases.contains(row.result) || (local.guards && local.guards->deferred.contains(row.result)))
                        errors.push_back("Local rewrite changes a held decoder row" + label +
                                         " operation=" + graph.operationDisplayName(row.operation));
                }
            }
        }
    }
    std::vector<partition::LocalStats> stats(schedule.nodes.size());
    std::vector<std::uint8_t> changed(schedule.nodes.size());
    // Re-derive each bounded expression, dominating substitute, and cache from
    // the frozen schedule. Comparing one node at a time bounds scratch space.
    partition::replayLocalNodes(graph, schedule, plan.options, threads,
        [&](std::size_t i, const partition::LocalNode& node, const partition::LocalStats& nodeStats) {
            changed[i] = plan.nodes[i] != node;
            stats[i] = nodeStats;
        });
    partition::LocalStats total;
    std::array<partition::LocalStats, 3> byKind{};
    std::array<partition::LocalStats, 2> byEvent{};
    const bool legacyProjection = schedule.partitionMode != partition::PartitionMode::EventTwoLayer;
    for (std::size_t i = 0; i < stats.size(); ++i) {
        if (changed[i])
            errors.push_back("Invalid stage-three local rewrite in node " + std::to_string(i));
        total += stats[i];
        if (legacyProjection) {
            byKind[static_cast<std::size_t>(schedule.nodes[i].kind)] += stats[i];
        } else {
            const auto event = schedule.nodes[i].snEvent->kind;
            byEvent[event == partition::EventKind::Top ? 0 : 1] += stats[i];
        }
    }
    if (total != plan.stats || (legacyProjection && byKind != plan.byKind) ||
        (!legacyProjection && byEvent != plan.byEvent))
        errors.emplace_back("Stage-three local rewrite count does not match its node plans");
    return errors;
}

namespace {

bool checkSegmentFrame(const Shape::NodeSegments& segments, const std::vector<Statement>& statements,
                       std::string_view epilogue)
{
    const auto identifierChar = [](unsigned char ch) { return std::isalnum(ch) || ch == '_'; };
    struct Field {
        std::size_t cells = 0;
        bool referenced = false;
        bool writeEnable = false;
        bool assigned = false;
    };
    const auto parseIndex = [](std::string_view text, std::size_t& index) {
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), index);
        return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
    };
    std::unordered_map<std::string_view, Field> fields;
    for (const std::string_view declaration : segments.fields) {
        if (!declaration.ends_with(';')) return false;
        const auto initializer = declaration.find(" = ");
        auto end = initializer == std::string_view::npos ? declaration.size() - 1 : initializer;
        if (declaration.ends_with("{};")) end -= 2;
        Field field;
        field.writeEnable = declaration.starts_with("bool grh_write_enabled_");
        if (end != 0 && declaration[end - 1] == ']') {
            const auto bracket = declaration.rfind('[', end - 1);
            if (bracket == std::string_view::npos ||
                !parseIndex(declaration.substr(bracket + 1, end - bracket - 2), field.cells) ||
                field.cells == 0)
                return false;
            end = bracket;
        }
        auto begin = end;
        while (begin > 0 && identifierChar(declaration[begin - 1])) --begin;
        if (begin == 0 || declaration[begin - 1] != ' ' || begin == end ||
            !fields.try_emplace(declaration.substr(begin, end - begin), field).second)
            return false;
    }
    const auto checkReferences = [&](std::string_view code) {
        constexpr std::string_view prefix = "frame.";
        for (std::size_t i = 0; i < code.size(); ++i) {
            if (code[i] == '"' || code[i] == '\'') {
                const auto quote = code[i];
                while (++i < code.size() && code[i] != quote)
                    if (code[i] == '\\' && i + 1 < code.size()) ++i;
                continue;
            }
            if (code[i] != 'f' || (i > 0 && (identifierChar(code[i - 1]) || code[i - 1] == '.')) ||
                !code.substr(i).starts_with(prefix))
                continue;
            const auto begin = i + prefix.size();
            auto end = begin;
            while (end < code.size() && identifierChar(code[end])) ++end;
            const auto field = fields.find(code.substr(begin, end - begin));
            if (field == fields.end()) return false;
            if (field->second.cells != 0) {
                const auto close = code.find(']', end);
                std::size_t index;
                if (end == code.size() || code[end] != '[' || close == std::string_view::npos ||
                    !parseIndex(code.substr(end + 1, close - end - 1), index) || index >= field->second.cells)
                    return false;
                end = close + 1;
            }
            field->second.referenced = true;
            if (field->second.writeEnable && code.substr(end).starts_with(" = ")) field->second.assigned = true;
            i = end - 1;
        }
        return true;
    };
    std::size_t begin = 0;
    for (std::size_t i = 0; i < segments.ends.size(); ++i) {
        if (!segments.callGuards.empty() && !segments.callGuards[i].empty()) {
            const std::string_view guard = segments.callGuards[i];
            if (!guard.starts_with("frame.")) return false;
            const auto field = fields.find(guard.substr(6));
            if (field == fields.end() || !field->second.writeEnable || !field->second.assigned) return false;
        }
        for (; begin < segments.ends[i]; ++begin)
            if (!checkReferences(statements[begin].code)) return false;
    }
    return checkReferences(epilogue) &&
           std::ranges::all_of(fields, [](const auto& field) { return field.second.referenced; });
}

void verifyHotPlan(const Graph& graph, const partition::Schedule& schedule, const Shape& shape,
                   std::vector<std::string>& issues)
{
    const auto& activity = shape.activity;
    if (!activity.hotPlan) return;
    const auto& hp = *activity.hotPlan;
    const std::size_t nodeCount = schedule.nodes.size();
    const std::size_t slotCount = schedule.compute.size();
    if (hp.nodes.size() != nodeCount || hp.guardLeaderSlot.size() != slotCount || !hp.dominantDetector) {
        issues.emplace_back("HotPlan H01: size or dominant detector mismatch");
        return;
    }
    for (std::size_t n = 0; n < nodeCount; ++n) {
        const auto& hn = hp.nodes[n];
        const auto& node = schedule.nodes[n];
        if (hn.mode == ActivityPlan::HotMode::DirectFastPure) {
            if (hn.direct != ActivityPlan::DirectKind::DominantOnly || !hn.permanentlyDeadActivity)
                issues.emplace_back("HotPlan H03: unsupported direct kind on node " + std::to_string(n));
            if (!node.snEvent || node.snEvent->kind != EventKind::Gate || node.snEvent->detectors.size() != 1 ||
                node.snEvent->detectors.front() != hp.dominantDetector || node.decodeFamily ||
                !node.decodeFamilies.empty() || activity.stickyEnable.contains(n))
                issues.emplace_back("HotPlan H03: DirectFastPure node violates dominant-only gate " + std::to_string(n));
            for (const auto op : node.members) {
                const auto k = graph.opKind(op);
                if (isWrite(k) || sim::isWriter(k) || k == sim::op::dpicCall || k == sim::op::systemTask ||
                    k == dialect::grh::op::dpicCall || k == dialect::grh::op::systemTask ||
                    k == sim::op::systemFunction || k == simplify::fixedPoint) {
                    issues.emplace_back("HotPlan H02: DirectFastPure node violates purity " + std::to_string(n));
                    break;
                }
            }
            const auto slot = activity.slots[n];
            const auto bit = std::uint64_t{1} << (slot % activityWordBits);
            if ((hp.deadWordMask[slot / activityWordBits] & bit) == 0)
                issues.emplace_back("HotPlan H05: DirectFastPure node missing from deadWordMask");
        }
    }
    for (std::size_t g = 0; g < hp.groups.size(); ++g) {
        const auto& grp = hp.groups[g];
        if (grp.memberCount < 2 || grp.memberCount > 8 || grp.physicalByte >= hp.bytes.size()) {
            issues.emplace_back("HotPlan H07: invalid GuardGroup size/byte " + std::to_string(g));
            continue;
        }
        std::uint8_t expectMask = 0;
        for (std::uint32_t k = 0; k < grp.memberCount; ++k) {
            const auto slot = grp.firstSlot + k;
            if (slot >= slotCount || activity.byteIndex(slot) != grp.physicalByte) {
                issues.emplace_back("HotPlan H07: GuardGroup spans physical byte " + std::to_string(g));
                break;
            }
            const auto n = schedule.compute[slot];
            if (hp.nodes[n].mode != ActivityPlan::HotMode::GuardedGroup || hp.nodes[n].group != g)
                issues.emplace_back("HotPlan H07: GuardGroup member mismatch " + std::to_string(g));
            if (k > 0 && hp.guardLeaderSlot[slot] != grp.firstSlot)
                issues.emplace_back("HotPlan H07: GuardGroup leader mapping mismatch " + std::to_string(g));
            expectMask |= static_cast<std::uint8_t>(1U << (slot % 8));
        }
        if (expectMask != grp.memberMask || grp.leaderBit != (1U << (grp.firstSlot % 8)))
            issues.emplace_back("HotPlan H07: GuardGroup bitmask mismatch " + std::to_string(g));
    }
    for (std::size_t b = 0; b < schedule.boundaries.size(); ++b) {
        for (const auto& raw : activity.valueMasks(b)) {
            if (raw.word < hp.deadWordMask.size() && (raw.backward & hp.deadWordMask[raw.word]) != 0)
                issues.emplace_back("HotPlan H11: dead DirectFastPure node has incoming backward bit on boundary " +
                                    std::to_string(b));
            const auto eff = activity.effectiveWordMask(raw);
            const auto base = raw.word * activityWordBits;
            for (auto bits = raw.mask; bits; bits &= bits - 1) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
                const auto slot = base + bit;
                const bool isDead = raw.word < hp.deadWordMask.size() && ((hp.deadWordMask[raw.word] >> bit) & 1ULL);
                const auto leader = slot < hp.guardLeaderSlot.size() ? hp.guardLeaderSlot[slot] : noNode;
                const auto dstBit = leader != noNode ? (leader % activityWordBits) : bit;
                const bool isLive = ((eff.mask >> dstBit) & 1ULL) != 0;
                if (isDead == isLive) {
                    issues.emplace_back("HotPlan H04: target partition violation on boundary " + std::to_string(b));
                    break;
                }
            }
        }
    }
}

} // namespace

std::vector<std::string> verifyShape(const Graph& graph, const partition::Schedule& schedule,
                                    const Shape& shape, std::size_t threads, const partition::LocalPlan* local)
{
    std::vector<std::string> issues;
    if (shape.nodes.size() != schedule.nodes.size() || shape.nodeGates.size() != schedule.nodes.size() ||
        shape.nodeSegments.size() != schedule.nodes.size() ||
        shape.nodeEpilogues.size() != schedule.nodes.size() ||
        shape.nba.size() != schedule.states.size() || shape.nodeDispatchStatements.size() != schedule.nodes.size() ||
        shape.nodeUsesActivityTables.size() != schedule.nodes.size() ||
        (local && local->nodes.size() != schedule.nodes.size())) {
        issues.emplace_back("Shape partition, gates or NBA table differ from the stage-two checkpoint");
        return issues;
    }
    if (shape.className.empty() || shape.fileStem.empty())
        issues.emplace_back("Shape lacks model class or file name");
    if (shape.boundaryValues.size() != schedule.boundaries.size())
        issues.emplace_back("Shape boundary count differs from the stage-two checkpoint");
    for (const auto& [node, guard] : shape.stickyWrites)
        if (node >= schedule.nodes.size() || !shape.activity.stickyEnable.contains(node))
            issues.emplace_back("Unexpected sticky write guard for node " + std::to_string(node));
    for (const auto& [node, guard] : shape.privateWrites)
        if (node >= schedule.nodes.size() || schedule.partitionMode != partition::PartitionMode::EventTwoLayer)
            issues.emplace_back("Unexpected private write guard for node " + std::to_string(node));
    if (schedule.partitionMode == partition::PartitionMode::EventTwoLayer &&
        shape.stringLiterals != emit::shape_detail::planStringLiterals(graph))
        issues.emplace_back("Event-two-layer string literals differ from graph constants and aliases");
    checkBoundaryStorage(shape, schedule, issues);
    Boundaries boundaries;
    std::vector<std::uint8_t> producesBoundary(schedule.nodes.size());
    if (schedule.demand || schedule.partitionMode == PartitionMode::EventTwoLayer ||
        std::ranges::any_of(shape.nodeSegments, [](const auto& row) { return row.taskEnableBoundary.has_value(); })) {
        boundaries.reserve(schedule.boundaries.size());
        for (std::size_t i = 0; i < schedule.boundaries.size(); ++i) {
            const auto& row = schedule.boundaries[i];
            boundaries.emplace(row.value, i);
            if (row.producer < producesBoundary.size()) producesBoundary[row.producer] = 1;
        }
    }
    if (!validDemand(graph, schedule, shape, boundaries))
        issues.emplace_back("Invalid task data program or accumulator layout");
    std::unordered_map<OperationId, std::string_view, OperationIdHash> detectorSlots;
    if (schedule.partitionMode == partition::PartitionMode::EventTwoLayer) {
        detectorSlots.reserve(shape.eventDetectorSlots.size());
        for (const auto& [detector, slot] : shape.eventDetectorSlots) {
            if (slot.empty() || !detectorSlots.emplace(detector, slot).second)
                issues.emplace_back("Event detector persistent slot table is malformed");
        }
        std::unordered_set<OperationId, OperationIdHash> writtenDetectors;
        for (const auto& statement : shape.event) {
            const auto found = detectorSlots.find(statement.operation);
            if (found != detectorSlots.end() &&
                statement.code.find("\n" + std::string(found->second) + " = ") != std::string::npos)
                writtenDetectors.insert(statement.operation);
        }
        for (const auto& [detector, slot] : shape.eventDetectorSlots)
            if (!writtenDetectors.contains(detector))
                issues.emplace_back("Event detector persistent slot is not written by p_event: " +
                                    std::to_string(detector.index));
        std::unordered_set<OperationId, OperationIdHash> expectedDetectors;
        for (const auto& node : schedule.nodes) {
            if (!node.snEvent || node.snEvent->kind == partition::EventKind::Empty)
                continue;
            expectedDetectors.insert(node.snEvent->detectors.begin(), node.snEvent->detectors.end());
        }
        if (detectorSlots.size() != expectedDetectors.size())
            issues.emplace_back("Event detector persistent slot table differs from sn_event detectors");
        for (const auto detector : expectedDetectors)
            if (!detectorSlots.contains(detector))
                issues.emplace_back("Event detector has no persistent Event slot");
        const auto priorIssues = issues.size();
        checkActivity(graph, schedule, shape, boundaries, threads, issues);
        if (issues.size() == priorIssues)
            checkEventActivityPublications(graph, schedule, shape, boundaries, threads, issues);
    } else if (shape.activity.preciseRoundContinuation) {
        checkActivity(graph, schedule, shape, boundaries, threads, issues);
    } else if (!shape.activity.stickyEnable.empty()) {
        issues.emplace_back("Sticky enable requires Event-two-layer byte dispatch");
    }
    checkDecoders(graph, schedule, shape, issues);
    const auto boundaryCount = std::min(shape.boundaryValues.size(), schedule.boundaries.size());
    const auto nodeCount = schedule.nodes.size();
    const auto stateEnd = nodeCount + schedule.states.size();
    const auto boundaryEnd = stateEnd + boundaryCount;
    const auto& slotsByDetector = detectorSlots;
    std::vector<std::vector<std::string>> sections(boundaryEnd + shape.fixedPoints.size());
    checkRows(sections.size(), threads, [&](std::size_t i) {
        if (i < nodeCount) {
            const auto label = "Compute node " + std::to_string(i);
            const auto& gate = shape.nodeGates[i];
            if (schedule.partitionMode == partition::PartitionMode::EventTwoLayer) {
                const auto& event = schedule.nodes[i].snEvent;
                std::string expectedGate;
                bool validGate = false;
                if (event && event->kind == partition::EventKind::Top)
                    validGate = event->detectors.empty() && gate == "true";
                if (event && event->kind == partition::EventKind::Gate) {
                    bool complete = !event->detectors.empty();
                    for (const auto detector : event->detectors) {
                        const auto found = slotsByDetector.find(detector);
                        if (found == slotsByDetector.end()) {
                            complete = false;
                            break;
                        }
                        if (!expectedGate.empty()) expectedGate += " || ";
                        expectedGate += '(';
                        expectedGate += found->second;
                        expectedGate += " != 0)";
                    }
                    validGate = complete && gate == expectedGate;
                }
                if (!validGate)
                    sections[i].emplace_back(label + " has an inconsistent sn_event gate");
            } else if (gate.empty() || (gate == "true") != schedule.nodes[i].gate.empty()) {
                sections[i].emplace_back(label + " has an inconsistent event gate");
            }
            const auto& segments = shape.nodeSegments[i];
            const auto& ends = segments.ends;
            if ((!ends.empty() && (ends.front() == 0 || ends.back() != shape.nodes[i].size() ||
                                   std::ranges::adjacent_find(ends, std::greater_equal{}) != ends.end())) ||
                (!segments.callGuards.empty() && (segments.callGuards.size() != ends.size() ||
                                                  schedule.partitionMode != PartitionMode::EventTwoLayer)) ||
                (ends.empty() && !segments.fields.empty()))
                sections[i].emplace_back(label + " has inconsistent segment boundaries");
            else if (!ends.empty() && !checkSegmentFrame(segments, shape.nodes[i], shape.nodeEpilogues[i]))
                sections[i].emplace_back(label + " has inconsistent segment frame storage");
            const auto& members = schedule.nodes[i].members;
            if (segments.taskEnableBoundary) {
                const auto boundary = *segments.taskEnableBoundary;
                const auto validTaskGuard = [&] {
                    if (ends.size() < 2 || !shape.activity.eventTwoLayer || shape.sampling ||
                        shape.activity.dynamicCounts || shape.activity.perfCounters ||
                        boundary >= schedule.boundaries.size() || boundary >= shape.boundarySlots.size() ||
                        shape.boundarySlots[boundary].empty()) return false;
                    if (producesBoundary[i]) return false;
                    bool found = false;
                    for (const auto operation : members) {
                        const auto kind = graph.opKind(operation);
                        if (!isInputSample(graph, operation) && simplify::removableLocally(graph, operation)) continue;
                        if (kind != sim::op::systemTask || isDelayedDisplay(graph, operation) ||
                            !graph.opResults(operation).empty() ||
                            graph.opOperands(operation)[1] != schedule.boundaries[boundary].value) return false;
                        const auto process = readAttribute<std::string>(graph, operation, "procKind");
                        if (process == "initial" || process == "final") return false;
                        found = true;
                    }
                    return found;
                };
                if (!validTaskGuard()) sections[i].emplace_back(label + " has an invalid task enable boundary");
            }
            if (schedule.partitionMode == PartitionMode::EventTwoLayer && local &&
                local->nodes[i].members.size() != members.size()) {
                sections[i].emplace_back(label + " has an inconsistent local member plan");
                return;
            }
            if (!schedule.nodes[i].decodeFamilies.empty()) {
                const auto expected = expectedDecoderStatements(schedule, schedule.nodes[i], local ? &local->nodes[i] : nullptr);
                checkStatements(graph, expected, shape.nodes[i], label, sections[i]);
            } else if (schedule.nodes[i].decodeFamily || !local) {
                checkStatements(graph, members, shape.nodes[i], label, sections[i]);
            } else if (std::ranges::none_of(local->nodes[i].members, &partition::LocalMember::omit)) {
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
    const auto& lanes = shape.activity.eventLanes;
    const auto layout = lanes.empty() ? EventLayout{} : eventLayout(graph, schedule);
    if (!lanes.empty()) {
        std::size_t limit = 0, count = 0;
        if (schedule.simThreads < 2 || lanes.size() != schedule.simThreads + 1 || shape.activity.dynamicCounts)
            issues.emplace_back("Event sequence count differs from the thread plan");
        for (const auto& lane : lanes) {
            const auto first = lane.firstWord * activityWordBits;
            if (first < limit || first > shape.activity.eventBlockCount ||
                lane.count > shape.activity.eventBlockCount - first)
                issues.emplace_back("Event dirty word ranges overlap or exceed storage");
            limit = first + lane.count;
            count += lane.count;
        }
        if (limit != shape.activity.eventBlockCount || count != shape.eventBlockEnds.size())
            issues.emplace_back("Event sequences do not cover the emitted blocks");
    }
    checkStatements(graph, layout.order.empty() ? schedule.cones.event : layout.order, shape.event, "Event cone", issues);
    checkStatements(graph, schedule.cones.output, shape.output, "Output cone", issues);
    checkOutputPorts(graph, schedule, shape, issues);
    checkOutputStorage(graph, schedule, shape, issues);
    std::unordered_map<OperationId, std::size_t, OperationIdHash> fixedUses;
    const auto countFixed = [&](std::span<const OperationId> operations) {
        for (const auto op : operations)
            if (graph.opKind(op) == simplify::fixedPoint)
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
    verifyHotPlan(graph, schedule, shape, issues);
    if (schedule.stateCut && schedule.stateCut->hierarchical) {
        const auto& cut = *schedule.stateCut;
        std::vector<std::uint32_t> nodeLane(schedule.nodes.size(), UINT32_MAX);
        if (schedule.mtasks) {
            for (const auto& task : schedule.mtasks->tasks) {
                for (auto n : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
                    if (n < nodeLane.size()) nodeLane[n] = static_cast<std::uint32_t>(task.thread);
            }
        }
        for (std::size_t s = 0; s < schedule.states.size(); ++s) {
            const auto& row = schedule.states[s];
            const std::uint32_t ownerIsl = s < cut.owner.size() ? cut.owner[s] : UINT32_MAX;
            const std::uint32_t islBegin = ownerIsl != UINT32_MAX ? ownerIsl * cut.lanesPerIsland : UINT32_MAX;
            const std::uint32_t islEnd = ownerIsl != UINT32_MAX ? islBegin + cut.lanesPerIsland : 0u;
            if (!row.writers.empty() && !requiresComputeWar(graph, schedule, s)) {
                const auto stateName = graph.operationDisplayName(row.declaration);
                if (!isDeferredExportState(schedule, s) ||
                    (row.declaration && graph.opKind(row.declaration) == grh::op::latch)) {
                    issues.emplace_back("W13-P2A: WAR relaxed for ineligible state " + stateName);
                    continue;
                }
                const auto* entry = shape.activity.transfer(s);
                if (!shape.activity.transfers || !entry || entry->dirty.empty() || entry->bit.empty()) {
                    issues.emplace_back("W13-P2A: Missing deferred transfer metadata for WAR-relaxed state " + stateName);
                    continue;
                }
                std::vector<OperationId> writeOps;
                for (auto wNode : row.writers) {
                    if (wNode >= schedule.nodes.size()) continue;
                    if (wNode < cut.islandOfNode.size() && cut.islandOfNode[wNode] != ownerIsl)
                        issues.emplace_back("W13-P2A: Writer outside owner island for WAR-relaxed state " + stateName);
                    if (schedule.mtasks && s < cut.commitOwner.size() &&
                        nodeLane[wNode] != cut.commitOwner[s])
                        issues.emplace_back("W13-P2A: Writer lane disagrees with exclusive commitOwner for " + stateName);
                    for (auto op : schedule.nodes[wNode].members)
                        if (isWrite(graph.opKind(op)) && stateDeclaration(graph, op) == row.declaration)
                            writeOps.push_back(op);
                }
                if (s >= cut.commitOwner.size() || cut.commitOwner[s] < islBegin || cut.commitOwner[s] >= islEnd)
                    issues.emplace_back("W13-P2A: commitOwner out of owning island range for " + stateName);
                if (entry->pending.empty()) {
                    for (auto op : writeOps) {
                        if (!shape.activity.transfers->logs.contains(op))
                            issues.emplace_back("W13-P2A: Missing port replay log for WAR-relaxed array state " + stateName);
                    }
                } else {
                    if (entry->single && writeOps.size() > 1) {
                        const bool validMerged = row.writers.size() == 1 &&
                            shape_detail::planMergedWrites(graph, schedule.nodes[row.writers.front()], shape)
                                .contains(row.declaration);
                        if (!validMerged)
                            issues.emplace_back("W13-P2A: entry.single disagrees with merged-write lowering for " + stateName);
                    }
                    if (!entry->single) {
                        for (auto op : writeOps) {
                            if (!shape.activity.transfers->logs.contains(op))
                                issues.emplace_back("W13-P2A: Missing multi-port scalar transfer log for " + stateName);
                        }
                    }
                }
            }
            if (!row.nba.empty()) {
                const auto stateName = graph.operationDisplayName(row.declaration);
                if (s < cut.exported.size() && cut.exported[s])
                    issues.emplace_back("W13-P2B: Exported hierarchical state illegally placed in LocalNba: " + stateName);
                if (s < cut.commitKind.size() && cut.commitKind[s] != CommitKind::LocalNba)
                    issues.emplace_back("W13-P2B: Hierarchical NBA state missing CommitKind::LocalNba: " + stateName);
                const auto lane = hierLocalNbaOwnerLane(schedule, s);
                if (lane < islBegin || lane >= islEnd)
                    issues.emplace_back("W13-P2B: Hierarchical LocalNba owner lane outside owning island for " + stateName);
            }
        }
    }
    if (schedule.mtasks && schedule.cacheGroups > 1) {
        const auto sparsePlan = buildSparseCommitPlan(graph, schedule);
        std::string err;
        if (!verifySparseCommitPlan(graph, schedule, sparsePlan, &err))
            issues.emplace_back("SparseCommitPlan verification failed: " + err);
    }
    if (shape.sparseCommit) {
        const auto& sc = *shape.sparseCommit;
        if (sc.enabled) {
            if (schedule.stateCut || !schedule.mtasks || schedule.cacheGroups <= 1)
                issues.emplace_back("SC01: SparseCommitLowering enabled on unsupported configuration");
            if (sc.inlineCommitEnabled)
                issues.emplace_back("SC17: Inline Phase-1 sparse commit must stay disabled");
            if (!sc.fireValue || sc.fireExpr.empty())
                issues.emplace_back("SC04: SparseCommitLowering missing certified fireValue/fireExpr");
            if (sc.isSparseState.size() != schedule.states.size() ||
                sc.isBankState.size() != schedule.states.size() ||
                sc.isLegacyState.size() != schedule.states.size())
                issues.emplace_back("SC01: SparseCommitLowering partition bitmap size mismatch");
            if (schedule.mtasks) {
                const auto& tasks = schedule.mtasks->tasks;
                std::vector<bool> keepAll(tasks.size(), true);
                const auto allPreds = projectMTaskPredecessors(graph, schedule, keepAll);
                MTaskOrder allOrder;
                allOrder.include(allPreds, keepAll);
                std::vector<std::uint32_t> nodeToTask(schedule.nodes.size(), UINT32_MAX);
                for (const auto& t : tasks)
                    for (auto n : std::span(schedule.compute).subspan(t.slotBegin, t.slotCount))
                        if (n < nodeToTask.size()) nodeToTask[n] = static_cast<std::uint32_t>(t.id);
                std::size_t maxOpIdx = 0;
                for (auto op : graph.operations()) maxOpIdx = std::max<std::size_t>(maxOpIdx, op.index);
                std::vector<std::uint32_t> opToTask(maxOpIdx + 1, UINT32_MAX);
                for (std::size_t n = 0; n < schedule.nodes.size(); ++n) {
                    if (nodeToTask[n] == UINT32_MAX) continue;
                    for (auto op : schedule.nodes[n].members)
                        if (op.index < opToTask.size()) opToTask[op.index] = nodeToTask[n];
                    const auto mapFam = [&](std::size_t famId) {
                        for (const auto& row : schedule.decodeFamilies.at(famId).rows) {
                            const auto d = graph.valueDef(row.result);
                            if (d && d.index < opToTask.size()) opToTask[d.index] = nodeToTask[n];
                        }
                    };
                    if (schedule.nodes[n].decodeFamily) mapFam(*schedule.nodes[n].decodeFamily);
                    for (const auto famId : schedule.nodes[n].decodeFamilies) mapFam(famId);
                }

                std::vector<std::uint8_t> seenState(schedule.states.size(), 0);
                std::set<std::pair<std::uint32_t, std::uint32_t>> seenOwnerSlots;
                std::set<std::tuple<std::uint32_t, std::uint8_t, std::uint32_t>> seenTypedSlots;
                for (const auto& e : sc.entries) {
                    if (e.stateIndex >= schedule.states.size() || seenState[e.stateIndex]++)
                        issues.emplace_back("SC02: Duplicate or out-of-range sparse stateIndex");
                    if (e.stateIndex < schedule.states.size()) {
                        const auto& st = schedule.states[e.stateIndex];
                        if (!st.writers.empty() || st.nba.size() != 1 || st.nba.front() != e.writeOp ||
                            st.declaration != e.declaration)
                            issues.emplace_back("SC03: SparseCommitEntry does not match peeled single-writer state");
                    }
                    if (e.ownerLane >= schedule.simThreads || e.anchorTask >= tasks.size() ||
                        tasks[e.anchorTask].thread != e.ownerLane)
                        issues.emplace_back("SC06: SparseCommitEntry ownerLane/anchorTask mismatch");
                    if (e.anchorTask < tasks.size() && !tasks[e.anchorTask].fixedWorker)
                        issues.emplace_back("SC07: SparseCommitEntry anchorTask missing fixedWorker pin");
                    const auto wArgs = graph.opOperands(e.writeOp);
                    if (wArgs.empty() || wArgs[0] != sc.fireValue)
                        issues.emplace_back("SC04: SparseCommitEntry fire operand differs from certified fireValue");
                    for (auto val : wArgs) {
                        const auto def = graph.valueDef(val);
                        if (!def || def.index >= opToTask.size() || opToTask[def.index] == UINT32_MAX) continue;
                        const auto pt = opToTask[def.index];
                        if (pt > e.anchorTask || (pt != e.anchorTask && !allOrder.ordered(pt, e.anchorTask)))
                            issues.emplace_back("SC08: SparseCommitEntry operand producer not directedly <= anchorTask");
                    }
                    if (!seenOwnerSlots.emplace(e.ownerLane, e.slotInOwner).second)
                        issues.emplace_back("SC11: Duplicate (ownerLane, slotInOwner) in SparseCommitLowering");
                    if (!seenTypedSlots.emplace(e.ownerLane, e.widthClass, e.localTypedIndex).second)
                        issues.emplace_back("SC11: Duplicate typed candidate slot in SparseCommitLowering");
                    if (e.dirtyWord != (e.slotInOwner >> 6) ||
                        e.dirtyBit != (UINT64_C(1) << (e.slotInOwner & 63U)))
                        issues.emplace_back("SC12: Inconsistent dirtyWord/dirtyBit in SparseCommitLowering");
                    if (e.stageCode.empty() || e.commitCode.empty())
                        issues.emplace_back("SC15: Empty stageCode/commitCode in SparseCommitLowering");
                }
                for (std::size_t s = 0; s < schedule.states.size(); ++s) {
                    const unsigned membership = static_cast<unsigned>(sc.isBankState[s] != 0) +
                        static_cast<unsigned>(sc.isSparseState[s] != 0) +
                        static_cast<unsigned>(sc.isLegacyState[s] != 0);
                    const bool hasNba = !shape.nba[s].empty();
                    if (hasNba && membership != 1)
                        issues.emplace_back("SC18: Non-disjoint or incomplete NBA partition for state " + std::to_string(s));
                    if (!hasNba && membership != 0)
                        issues.emplace_back("SC18: Empty NBA state marked in partition for state " + std::to_string(s));
                    if ((sc.isSparseState[s] != 0) != (seenState[s] != 0))
                        issues.emplace_back("SC18: isSparseState disagrees with entries for state " + std::to_string(s));
                }
            }
        }
    }
    return issues;
}

} // namespace wolvrix::lib::transform::partition
