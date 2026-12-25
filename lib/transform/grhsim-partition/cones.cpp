#include "transform/grhsim-partition/partition.hpp"

#include "structure-phases.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/system_function.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;
using OperationSet = std::unordered_set<OperationId, OperationIdHash>;

using OperationFlags = std::vector<uint8_t>;

// Kahn's ready set is indexed by the original operation position. One
// summary bit per nonempty word preserves the exact minimum-index order.
class ReadyOperations {
public:
    explicit ReadyOperations(std::size_t count) {
        do {
            count = std::max<std::size_t>(1, (count + 63) / 64);
            levels_.emplace_back(count);
        } while (count > 1);
    }

    bool empty() const { return !levels_.back().front(); }

    void push(uint32_t index) {
        for (auto& level : levels_) {
            auto& word = level[index / 64];
            const bool populated = word != 0;
            word |= uint64_t{1} << (index % 64);
            if (populated) break;
            index /= 64;
        }
    }

    uint32_t pop() {
        uint32_t index = 0;
        for (auto it = levels_.rbegin(); it != levels_.rend(); ++it)
            index = index * 64 + std::countr_zero((*it)[index]);
        auto cursor = index;
        for (auto& level : levels_) {
            auto& word = level[cursor / 64];
            word &= word - 1;
            if (word) break;
            cursor /= 64;
        }
        return index;
    }

private:
    std::vector<std::vector<uint64_t>> levels_;
};

OperationFlags walk(const Graph& graph, std::vector<OperationId> pending,
                    const OperationFlags& gateOperations, Cone phase,
                    const Cones* outputCones = nullptr, const OperationFlags* compute = nullptr)
{
    OperationFlags result(gateOperations.size());
    while (!pending.empty()) {
        const auto operation = pending.back();
        pending.pop_back();
        if (!operation || isDeclaration(graph.opKind(operation)))
            continue;
        const bool effect = isEvent(graph.opKind(operation)) ||
                            operationEffect(graph, operation) == OpEffect::External;
        const bool outputGateCanBeRecomputed = outputCones &&
                                               isOutputPhaseRecomputable(*outputCones, operation);
        if (phase == Cone::Compute ? gateOperations[operation.index] :
                                     effect || (phase == Cone::Output && gateOperations[operation.index] &&
                                                !outputGateCanBeRecomputed))
            continue;
        if (outputCones && (*compute)[operation.index] && !isOutputPhaseRecomputable(*outputCones, operation))
            continue;
        if (result[operation.index])
            continue;
        result[operation.index] = 1;
        auto operands = graph.opOperands(operation);
        if (phase == Cone::Compute && isDelayedDisplay(graph, operation))
            operands = operands.first(2);
        for (const auto value : operands)
            pending.push_back(graph.valueDef(value));
    }
    return result;
}

bool hasFire(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    return (isWrite(kind) && kind != sim::op::latchWritePort) ||
           (isCall(kind) && kind != sim::op::systemFunction &&
            readAttribute<bool>(graph, operation, "eventDriven").value_or(false));
}

bool outputDefinitionRecomputable(const Graph& graph, OperationId operation,
                                 const std::vector<uint8_t>& recomputable)
{
    const auto kind = graph.opKind(operation);
    if (isEvent(kind) || kind == sim::op::edgeDetect || kind == simplify::fixedPoint ||
        (!isRead(kind) && operationEffect(graph, operation) != OpEffect::Pure))
        return false;
    if ((kind == sim::op::systemFunction || kind == grh::op::systemFunction) &&
        grh::systemFunctionEffect(graph, operation) != "pure")
        return false;
    for (const auto operand : graph.opOperands(operation)) {
        const auto producer = graph.valueDef(operand);
        if (producer && !recomputable[producer.index])
            return false;
    }
    return true;
}
} // namespace

bool isOutputPhaseRecomputable(const Cones& cones, OperationId operation) noexcept
{
    return operation && operation.index < cones.outputRecomputable.size() &&
           cones.outputRecomputable[operation.index] != 0;
}

bool isDeclaration(OperationKind kind)
{
    const auto* definition = findOpDefinition(kind);
    return definition && definition->effect == OpEffect::Declaration;
}

bool isWrite(OperationKind kind)
{
    return sim::isWriter(kind);
}

bool isRead(OperationKind kind)
{
    return kind == grh::op::registerReadPort || kind == grh::op::registerReadArrayPort ||
           kind == grh::op::latchReadPort;
}

bool isCall(OperationKind kind)
{
    return kind == sim::op::systemTask || kind == sim::op::dpicCall;
}

bool isEvent(OperationKind kind)
{
    return isWrite(kind) || isCall(kind);
}

bool isDelayedDisplay(const Graph& graph, OperationId operation)
{
    if (graph.opKind(operation) != sim::op::systemTask)
        return false;
    const auto name = readAttribute<std::string>(graph, operation, "name").value_or("");
    return name == "$strobe" || name == "strobe" || name == "$monitor" || name == "monitor" ||
           name == "$fstrobe" || name == "fstrobe" || name == "$fmonitor" || name == "fmonitor";
}

std::span<const ValueId> activityOperands(const Graph& graph, OperationId operation)
{
    auto operands = graph.opOperands(operation);
    const auto kind = graph.opKind(operation);
    if (isEvent(kind) && kind != sim::op::latchWritePort)
        operands = operands.subspan(1);
    if (isDelayedDisplay(graph, operation))
        operands = operands.first(1);
    return operands;
}

bool isInputSample(const Graph& graph, OperationId operation)
{
    return graph.opKind(operation) == sim::op::systemFunction &&
           grh::systemFunctionEffect(graph, operation) == "sample";
}

Gate eventGate(const Graph& graph, OperationId operation)
{
    if (!hasFire(graph, operation))
        return {};
    Gate result;
    const auto operands = graph.opOperands(operation);
    if (operands.empty())
        throw std::invalid_argument("Missing fire for " + graph.operationDisplayName(operation));
    std::vector<ValueId> pending{operands.front()};
    OperationSet seen;
    while (!pending.empty()) {
        const auto producer = graph.valueDef(pending.back());
        pending.pop_back();
        if (!producer)
            throw std::invalid_argument("Invalid fire for " + graph.operationDisplayName(operation));
        if (!seen.insert(producer).second)
            continue;
        if (graph.opKind(producer) == sim::op::edgeDetect) {
            result.push_back(producer);
        } else if (graph.opKind(producer) == grh::op::bitOr &&
                   graph.opOperands(producer).size() == 2) {
            const auto args = graph.opOperands(producer);
            pending.insert(pending.end(), args.begin(), args.end());
        } else {
            throw std::invalid_argument("Invalid fire for " + graph.operationDisplayName(operation));
        }
    }
    std::ranges::sort(result, {}, &OperationId::index);
    if (result.empty())
        throw std::invalid_argument("Missing edge detectors for " + graph.operationDisplayName(operation));
    return result;
}

OperationId stateDeclaration(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    if (isWrite(kind))
        return sim::writerTarget(graph, operation);
    if (!isRead(kind))
        return {};
    const auto key = kind == grh::op::latchReadPort ? "latchSymbol" : "regSymbol";
    return graph.referencedOperation(operation, key);
}

std::vector<OperationId> topologicalOperations(const Graph& graph)
{
    const auto operations = graph.operations();
    const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<uint32_t> position(static_cast<std::size_t>(maxIndex) + 1);
    for (uint32_t i = 0; i < operations.size(); ++i)
        position[operations[i].index] = i;
    std::vector<std::size_t> count(operations.size());
    std::vector<std::size_t> offsets(operations.size() + 1);
    ReadyOperations ready(operations.size());
    bool ordered = true;
    for (uint32_t i = 0; i < operations.size(); ++i) {
        for (const auto value : graph.opOperands(operations[i]))
            if (const auto producer = graph.valueDef(value)) {
                ++offsets[position[producer.index]];
                ordered &= position[producer.index] < i;
                ++count[i];
            }
        if (count[i] == 0)
            ready.push(i);
    }
    if (ordered) return {operations.begin(), operations.end()};
    std::size_t total = 0;
    for (auto& offset : offsets) {
        total += offset;
        offset = total;
    }
    std::vector<uint32_t> successors(total);
    for (std::size_t i = operations.size(); i > 0; --i) {
        for (const auto value : graph.opOperands(operations[i - 1]))
            if (const auto producer = graph.valueDef(value))
                successors[--offsets[position[producer.index]]] = static_cast<uint32_t>(i - 1);
    }
    std::vector<OperationId> result;
    result.reserve(operations.size());
    while (!ready.empty()) {
        const auto op = ready.pop();
        result.push_back(operations[op]);
        for (std::size_t edge = offsets[op]; edge < offsets[op + 1]; ++edge) {
            const auto consumer = successors[edge];
            if (--count[consumer] == 0)
                ready.push(consumer);
        }
    }
    if (result.size() != operations.size())
        throw std::invalid_argument("Stage two requires an acyclic outer graph " + graph.symbol());
    return result;
}

Cones classifyConesForAnalysis(const Graph& graph, std::size_t threads, bool activityDrivenOutputs,
                               bool outputPhaseLocal)
{
    constexpr auto event = std::size_t{0};
    constexpr auto output = std::size_t{1};
    constexpr auto compute = std::size_t{2};
    std::array<std::vector<OperationId>, 3> roots;
    std::vector<ValueId> outputValues;
    for (const auto& port : graph.outputPorts())
        outputValues.push_back(port.value);
    for (const auto& port : graph.inoutPorts()) {
        outputValues.push_back(port.out);
        outputValues.push_back(port.oe);
    }
    const auto operations = graph.operations();
    const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    OperationFlags gateOperations(static_cast<std::size_t>(maxIndex) + 1);
    std::vector<ValueId> pending;
    for (const auto operation : operations) {
        const auto kind = graph.opKind(operation);
        if (kind == sim::op::edgeDetect && !gateOperations[operation.index]) {
            gateOperations[operation.index] = 1;
            roots[event].push_back(operation);
        }
        if (isEvent(kind) || operationEffect(graph, operation) == OpEffect::External)
            roots[compute].push_back(operation);
        if (isDelayedDisplay(graph, operation)) {
            const auto args = graph.opOperands(operation).subspan(2);
            outputValues.insert(outputValues.end(), args.begin(), args.end());
        }
        if (hasFire(graph, operation)) {
            pending.push_back(graph.opOperands(operation).front());
            while (!pending.empty()) {
                const auto producer = graph.valueDef(pending.back());
                pending.pop_back();
                if (!producer || gateOperations[producer.index])
                    continue;
                gateOperations[producer.index] = 1;
                roots[event].push_back(producer);
                if (graph.opKind(producer) != sim::op::edgeDetect) {
                    const auto args = graph.opOperands(producer);
                    pending.insert(pending.end(), args.begin(), args.end());
                }
            }
        }
    }
    for (const auto value : outputValues)
        roots[activityDrivenOutputs ? compute : output].push_back(graph.valueDef(value));
    const std::array phases{Cone::Event, Cone::Output, Cone::Compute};
    std::array<OperationFlags, 3> region;
    simplify::parallelFor(phases.size(), threads, [&](std::size_t i) {
        region[i] = walk(graph, std::move(roots[i]), gateOperations, phases[i]);
    });

    const auto topological = topologicalOperations(graph);
    // Declared but otherwise unobserved values can survive stage-one elimination.
    // Their ordinary dependencies must still be available in Compute.
    for (auto it = topological.rbegin(); it != topological.rend(); ++it) {
        const auto operation = *it;
        if (isDeclaration(graph.opKind(operation)))
            continue;
        if (!region[event][operation.index] && !region[output][operation.index])
            region[compute][operation.index] = 1;
        if (!region[compute][operation.index])
            continue;
        auto operands = graph.opOperands(operation);
        if (isDelayedDisplay(graph, operation))
            operands = operands.first(2);
        for (const auto value : operands) {
            const auto producer = graph.valueDef(value);
            if (producer && !gateOperations[producer.index] &&
                !isDeclaration(graph.opKind(producer)))
                region[compute][producer.index] = 1;
        }
    }

    Cones result;
    result.activityDrivenOutputs = activityDrivenOutputs;
    result.outputPhaseLocal = outputPhaseLocal;
    if (outputPhaseLocal) {
        result.outputRecomputable.resize(gateOperations.size());
        for (const auto operation : topological)
            result.outputRecomputable[operation.index] =
                outputDefinitionRecomputable(graph, operation, result.outputRecomputable);
        // A shared definition that depends on a sample or an effect is read
        // at its Compute publication. Output-only expressions can still use it.
        std::vector<OperationId> outputRoots;
        outputRoots.reserve(outputValues.size());
        for (const auto value : outputValues)
            outputRoots.push_back(graph.valueDef(value));
        region[output] = walk(graph, std::move(outputRoots), gateOperations, Cone::Output,
                              &result, &region[compute]);
    }
    const auto values = graph.values();
    const auto maxValueIndex = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
    constexpr uint8_t eventUse = 1, outputUse = 2;
    std::vector<uint8_t> external(static_cast<std::size_t>(maxValueIndex) + 1);
    const auto markOutputUse = [&](ValueId value) {
        if (!isOutputPhaseRecomputable(result, graph.valueDef(value)))
            external[value.index] |= outputUse;
    };
    for (const auto value : outputValues)
        markOutputUse(value);
    result.operations.reserve(operations.size());
    for (const auto operation : topological) {
        const bool inEvent = region[event][operation.index];
        const bool inOutput = region[output][operation.index];
        if (inEvent)
            result.event.push_back(operation);
        if (inOutput)
            result.output.push_back(operation);
        if (inEvent)
            for (const auto value : graph.opOperands(operation))
                external[value.index] |= eventUse;
        if (inOutput)
            for (const auto value : graph.opOperands(operation))
                markOutputUse(value);
        const auto owner = region[compute][operation.index] ? Cone::Compute :
                           inEvent ? Cone::Event : inOutput ? Cone::Output : Cone::Declaration;
        result.operations.emplace(operation, owner);
    }
    for (const auto value : values) {
        const auto producer = graph.valueDef(value);
        if (producer && region[compute][producer.index] && external[value.index]) {
            result.visible.push_back(value);
            if (outputPhaseLocal && (external[value.index] & outputUse))
                result.outputPublications.push_back(value);
        }
    }
    return result;
}

Cones classifyCones(const Graph& graph, std::size_t threads, bool activityDrivenOutputs,
                    const guide::Model&, bool outputPhaseLocal)
{
    auto result = classifyConesForAnalysis(graph, threads, activityDrivenOutputs, outputPhaseLocal);
    StructurePhases{graph}.recordCones(result);
    return result;
}

} // namespace wolvrix::lib::transform::partition
