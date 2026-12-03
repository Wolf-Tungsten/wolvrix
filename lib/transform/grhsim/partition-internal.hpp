#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_INTERNAL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_INTERNAL_HPP

#include "rewrite.hpp"
#include "transform/grhsim/validation.hpp"
#include "transform/verify.hpp"

#include <functional>
#include <map>
#include <queue>

namespace wolvrix::lib::transform::grhsim::detail {

// The F42 caller only places post-commit output cones; it never creates an Event phase.
void assignPhaseOwners(Graph& graph, bool extractEvents, bool& changed);

std::string cycleDiagnostic(const Graph& graph, std::span<const std::size_t> remaining,
                            std::span<const OperationId> nextEffect);

inline constexpr std::string_view kSampleBoundary = "grhsim.sampleBoundary";

inline bool declaration(const Graph& graph, OperationId op) {
    return operationEffect(graph, op) == OpEffect::Declaration;
}

std::string verifyGraph(const Graph& graph, bool eventPartitionsRecorded);

inline const std::string kPartitionValidation = "grhsim.partitionValidation";

struct PartitionValidation {
    core::DesignStamp stamp;
    bool bindings;
};

inline void rememberPartitionValidation(const Graph& graph, core::SessionStore* session, bool bindings) {
    if (session)
        session->insert_or_assign(kPartitionValidation,
            std::make_unique<core::SessionSlotValue<PartitionValidation>>(
                PartitionValidation{core::DesignStamp::capture(graph), bindings}));
}

inline Graph& partitionGraph(Design& design, std::string_view top, core::SessionStore* session) {
    Graph& graph = selectGraph(design, top);
    core::PassManager verifier;
    verifier.addPass(std::make_unique<GrhVerifyPass>());
    core::PassDiagnostics diagnostics;
    if (!verifier.run(design, diagnostics).success) {
        std::string message = "Invalid input graph";
        for (const auto& diagnostic : diagnostics.messages()) message += "; " + diagnostic.message;
        throw std::invalid_argument(message);
    }
    const PartitionValidation* previous = nullptr;
    if (session) {
        const auto entry = session->find(kPartitionValidation);
        if (entry != session->end()) {
            const auto* slot = dynamic_cast<const core::SessionSlotValue<PartitionValidation>*>(entry->second.get());
            if (slot && slot->value.stamp.matches(graph)) previous = &slot->value;
        }
    }
    if (!previous) {
        if (const auto problem = ::wolvrix::lib::transform::grhsim::verifyGraph(graph); !problem.empty())
            throw std::invalid_argument(problem);
    }
    // A mutable SemanticTree is available independently of the design
    // revision. Its source-node liveness is the only tree data bindings use.
    const auto* tree = graph.semanticTree();
    const auto bindings = graph.semanticBindings();
    if (!previous || !previous->bindings || !std::ranges::all_of(bindings, [&](const auto& binding) {
            return tree && tree->contains(binding.semantic);
        })) {
        if (const auto errors = graph.validateSemanticBindings(); !errors.empty())
            throw std::invalid_argument(errors.front());
    }
    return graph;
}

inline void verifyPartitionResult(const Graph& graph, core::SessionStore* session,
                                  bool eventPartitionsRecorded = false) {
    if (const auto problem = verifyGraph(graph, eventPartitionsRecorded); !problem.empty())
        throw std::logic_error(problem);
    for (const auto op : graph.operations())
        if (const auto problem = verifyOpDefinition(graph, op); !problem.empty()) throw std::logic_error(problem);
    if (const auto errors = graph.validateSemanticBindings(); !errors.empty()) throw std::logic_error(errors.front());
    rememberPartitionValidation(graph, session, true);
}

// IDs are local tie breakers only; persisted keys are independent text attrs.
inline std::vector<OperationId> topological(const Graph& graph,
                                           const std::function<bool(OperationId)>& include,
                                           const std::function<uint64_t(OperationId)>& priority = {}) {
    const auto operations = graph.operations();
    uint32_t last = 0;
    for (const auto op : operations) last = std::max(last, op.index);
    // Local read-only tables: no IDs survive a mutation or freeze. Payload
    // edges are already represented by the graph's borrowed use-lists.
    std::vector<uint8_t> included(static_cast<std::size_t>(last) + 1);
    std::vector<std::size_t> degree(included.size());
    std::vector<OperationId> effectNext(included.size());
    std::vector<uint64_t> priorities(priority ? included.size() : 0);
    std::size_t count = 0;
    for (const auto op : operations) if (include(op)) {
        included[op.index] = 1; ++count;
        if (priority) priorities[op.index] = priority(op);
    }
    for (const auto op : operations) if (included[op.index])
        for (const auto value : graph.opOperands(op)) {
            const auto producer = graph.valueDef(value);
            if (producer && included.at(producer.index)) ++degree[op.index];
        }
    std::map<int64_t, OperationId> effects;
    for (const auto op : operations) if (included[op.index])
        if (const auto order = core::readAttribute<int64_t>(graph, op, "grhsim.effectOrder")) {
            if (*order < 0 || !effects.emplace(*order, op).second)
                throw std::invalid_argument("Invalid or duplicate effect order");
        }
    OperationId previous;
    for (const auto& [order, op] : effects) {
        if (previous) { ++degree[op.index]; effectNext[previous.index] = op; }
        previous = op;
    }
    const auto compare = [&](OperationId left, OperationId right) {
        if (priority && priorities[left.index] != priorities[right.index]) return priorities[left.index] > priorities[right.index];
        return left.index > right.index;
    };
    std::priority_queue<OperationId, std::vector<OperationId>, decltype(compare)> ready(compare);
    for (const auto op : operations) if (included[op.index] && degree[op.index] == 0) ready.push(op);
    std::vector<OperationId> result;
    result.reserve(count);
    while (!ready.empty()) {
        const auto op = ready.top(); ready.pop(); result.push_back(op);
        for (const auto value : graph.opResults(op))
            for (const auto& user : graph.valueUsers(value))
                if (included.at(user.operation.index) && --degree[user.operation.index] == 0) ready.push(user.operation);
        if (const auto next = effectNext[op.index]; next && --degree[next.index] == 0) ready.push(next);
    }
    if (result.size() != count) throw std::invalid_argument(cycleDiagnostic(graph, degree, effectNext));
    return result;
}

inline void remapOperandBinding(const Graph& graph, SemanticBinding& binding,
                                std::span<const ValueId> before, std::span<const ValueId> after) {
    if (binding.role == SemanticBindingRole::RegisterNext) {
        if (const auto data = dialect::grhsim::writerDataOperandIndex(graph.opKind(binding.operation), before.size());
            data && binding.value == before[*data])
            binding.value = after[*data];
    } else if (binding.role == SemanticBindingRole::MemoryReadAddress) {
        const auto found = std::find(before.begin(), before.end(), binding.value);
        if (found != before.end()) binding.value = after[found - before.begin()];
    }
}

inline void rewirePartitionOperands(Graph& graph, OperationId op, std::span<const ValueId> operands) {
    const auto current = graph.opOperands(op);
    if (std::equal(current.begin(), current.end(), operands.begin(), operands.end())) return;
    auto bindings = graph.semanticBindingsForOperation(op);
    for (auto& binding : bindings) remapOperandBinding(graph, binding, current, operands);
    for (std::size_t i = 0; i < operands.size(); ++i)
        if (operands[i] != graph.opOperands(op)[i]) graph.replaceOperand(op, i, operands[i]);
    if (!bindings.empty()) graph.replaceSemanticBindingsForOperation(op, bindings, true);
}

inline void rewirePartitionOperand(Graph& graph, OperationId op, std::size_t slot, ValueId value) {
    auto bindings = graph.semanticBindingsForOperation(op);
    if (bindings.empty()) {
        graph.replaceOperand(op, slot, value);
        return;
    }
    const auto operands = graph.opOperands(op);
    std::vector<ValueId> replacements(operands.begin(), operands.end());
    replacements[slot] = value;
    for (auto& binding : bindings) remapOperandBinding(graph, binding, operands, replacements);
    graph.replaceOperand(op, slot, value);
    graph.replaceSemanticBindingsForOperation(op, bindings, true);
}

inline OperationId cloneOperation(Graph& graph, OperationId source,
                                  std::span<const ValueId> operands, const Owner& destination) {
    const Operation old = graph.getOperation(source);
    const auto bindings = graph.semanticBindingsForOperation(source);
    const auto op = graph.createOperation(old.kind());
    for (const auto& attr : old.attrs()) graph.setAttr(op, attr.key, attr.value);
    graph.mergeOpSemanticIds(op, source);
    graph.setAttr(op, kPartition, destination);
    if (ingest::node::annotated(graph, source)) graph.setAttr(op, "grhsim.nodeClone", true);
    if (old.srcLoc()) graph.setOpSrcLoc(op, *old.srcLoc());
    for (const auto value : operands) graph.addOperand(op, value);
    for (const auto value : old.results()) {
        const auto result = graph.createValue(graph.valueLogicalType(value));
        graph.addValueSemanticIds(result, graph.valueSemanticIds(value));
        if (const auto location = graph.getValue(value).srcLoc()) graph.setValueSrcLoc(result, *location);
        graph.addResult(op, result);
    }
    if (graph.semanticTree()) {
        for (auto use : graph.semanticBoundaryUsesForOperation(source)) {
            use.user = op;
            if (use.operandIndex != std::numeric_limits<uint32_t>::max())
                use.value = operands[use.operandIndex];
            graph.addSemanticBoundaryUse(std::move(use));
        }
        const auto results = graph.opResults(op);
        for (auto binding : bindings) {
            remapOperandBinding(graph, binding, old.operands(), operands);
            const auto result = std::find(old.results().begin(), old.results().end(), binding.value);
            if (result != old.results().end()) binding.value = results[result - old.results().begin()];
            binding.operation = op;
            graph.addSemanticBinding(std::move(binding));
        }
    }
    return op;
}

}
#endif
