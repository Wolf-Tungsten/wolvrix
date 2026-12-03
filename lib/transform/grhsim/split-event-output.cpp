#include "transform/grhsim/split-event-output.hpp"

#include "partition-internal.hpp"

namespace wolvrix::lib::transform::grhsim {
namespace {
using namespace core;
using namespace detail;
}

// Kahn's residual also contains acyclic consumers of the cycle. Follow
// residual predecessors to a true cycle, then intersect the two reachability
// sets of a cycle member to report its full SCC. Only built on failure.
std::string detail::cycleDiagnostic(const Graph& graph, std::span<const std::size_t> remaining,
                                    std::span<const OperationId> nextEffect) {
    std::unordered_map<OperationId, OperationId, OperationIdHash> prevEffect;
    OperationId start;
    for (const auto op : graph.operations()) {
        if (remaining[op.index] && !start) start = op;
        if (nextEffect[op.index]) prevEffect.emplace(nextEffect[op.index], op);
    }
    const auto predecessors = [&](OperationId op, const auto& visit) {
        for (const auto value : graph.opOperands(op)) {
            const auto producer = graph.valueDef(value);
            if (producer && remaining[producer.index]) visit(producer);
        }
        if (const auto it = prevEffect.find(op); it != prevEffect.end() && remaining[it->second.index])
            visit(it->second);
    };
    const auto successors = [&](OperationId op, const auto& visit) {
        for (const auto value : graph.opResults(op))
            for (const auto& user : graph.valueUsers(value))
                if (remaining[user.operation.index]) visit(user.operation);
        if (const auto next = nextEffect[op.index]; next && remaining[next.index]) visit(next);
    };

    std::vector<OperationId> path;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> position;
    while (position.emplace(start, path.size()).second) {
        path.push_back(start);
        OperationId previous;
        predecessors(start, [&](OperationId op) { if (!previous) previous = op; });
        start = previous;
    }
    const auto reachable = [&](const auto& neighbors) {
        std::unordered_set<OperationId, OperationIdHash> seen{start};
        std::vector<OperationId> stack{start};
        while (!stack.empty()) {
            const auto op = stack.back();
            stack.pop_back();
            neighbors(op, [&](OperationId next) {
                if (seen.insert(next).second) stack.push_back(next);
            });
        }
        return seen;
    };
    const auto forwards = reachable(successors);
    const auto backwards = reachable(predecessors);
    std::string message = "Combinational cycle in simulation graph, SCC members:";
    for (const auto op : graph.operations())
        if (forwards.contains(op) && backwards.contains(op)) message += " " + graph.operationDisplayName(op);
    message += "; cycle edges: " + graph.operationDisplayName(start);
    for (auto i = path.size(); i-- > position.at(start);)
        message += " -> " + graph.operationDisplayName(path[i]);
    return message;
}

void detail::assignPhaseOwners(Graph& graph, bool extractEvents, bool& changed) {
    const auto include = [&](OperationId op) {
        return !declaration(graph, op) && (extractEvents || !isStaticFireConstant(graph, op));
    };
    auto topo = topological(graph, include);
    // Rewrites can append an earlier call's pure producer after a later
    // independent call. Prioritize each call's complete dependency cone,
    // so incidental pure-op placement does not reorder external effects.
    std::unordered_map<OperationId, uint64_t, OperationIdHash> urgency;
    uint64_t callOrdinal = 0;
    for (const auto op : topo) urgency.emplace(op, UINT64_MAX);
    for (const auto op : graph.operations())
        if (operationEffect(graph, op) == OpEffect::External) urgency.at(op) = callOrdinal++;
    for (auto it = topo.rbegin(); it != topo.rend(); ++it)
        for (const auto value : graph.opOperands(*it)) {
            const auto producer = graph.valueDef(value);
            if (const auto found = urgency.find(producer); found != urgency.end()) found->second = std::min(found->second, urgency.at(*it));
        }
    topo = topological(graph, include, [&](OperationId op) { return urgency.at(op); });
    const std::vector<Port> outputs(graph.outputPorts().begin(), graph.outputPorts().end());
    const std::vector<InoutPort> inouts(graph.inoutPorts().begin(), graph.inoutPorts().end());
    // Demand bits are Compute, Event and Output, respectively.
    std::unordered_map<OperationId, uint8_t, OperationIdHash> demand;
    std::vector<std::pair<OperationId, unsigned>> pending;
    const auto need = [&](ValueId value, unsigned region) {
        if (const auto producer = graph.valueDef(value)) pending.emplace_back(producer, region);
    };
    for (const auto op : topo) {
        if (extractEvents && graph.opKind(op) == dialect::grhsim::op::edgeDetect) pending.emplace_back(op, 1);
        else if (!canCloneOperation(graph, op)) pending.emplace_back(op, 0);
    }
    const auto eventOperand = [&](OperationId op) {
        if (!extractEvents) return false;
        const auto kind = graph.opKind(op);
        if (dialect::grhsim::isWriter(kind) && kind != dialect::grhsim::op::latchWritePort)
            return true;
        return core::readAttribute<bool>(graph, op, "eventDriven").value_or(false);
    };
    for (const auto& port : outputs) need(port.value, 2);
    for (const auto& port : inouts) { need(port.out, 2); need(port.oe, 2); }
    std::unordered_set<uint32_t> anchored;
    for (const auto symbol : graph.declaredSymbols()) anchored.insert(symbol.value);
    for (const auto& group : graph.generateGroups()) for (const auto symbol : group.symbols) anchored.insert(symbol.value);
    // Undemanded declared values remain visible without forcing a duplicate
    // Compute evaluation when the original can move to Event or Output.
    const auto propagate = [&] {
        while (!pending.empty()) {
            auto [op, region] = pending.back(); pending.pop_back();
            if (declaration(graph, op)) continue;
            if (extractEvents && graph.opKind(op) == dialect::grhsim::op::edgeDetect) region = 1;
            else if (!canCloneOperation(graph, op)) region = 0;
            const auto mask = uint8_t(1u << region);
            if (demand[op] & mask) continue;
            demand[op] |= mask;
            const auto inputs = graph.opOperands(op);
            for (std::size_t slot = 0; slot < inputs.size(); ++slot)
                need(inputs[slot], slot == 0 && eventOperand(op) ? 1 : region);
        }
    };
    propagate();
    for (const auto op : topo) if (!demand[op]) {
        bool declared = anchored.contains(graph.operationSymbol(op).value);
        for (const auto value : graph.opResults(op)) declared |= anchored.contains(graph.valueSymbol(value).value);
        if (declared) pending.emplace_back(op, 0);
    }
    propagate();

    changed = true;
    int64_t effectOrder = 0;
    for (const auto op : topo)
        if (operationEffect(graph, op) == OpEffect::External)
            graph.setAttr(op, "grhsim.effectOrder", effectOrder++);
    std::unordered_map<ValueId, std::array<ValueId, 3>, ValueIdHash> variants;
    const std::array<Owner, 3> owners{Owner{"compute"}, Owner{"event"}, Owner{"output"}};
    const auto resolve = [&](ValueId input, unsigned region) {
        const auto found = variants.find(input);
        if (found == variants.end()) return input; // Top inputs or a later dead op.
        if (found->second[region]) return found->second[region];
        const auto producer = graph.valueDef(input);
        if (operationEffect(graph, producer) == OpEffect::External)
            graph.setAttr(producer, kSampleBoundary, true);
        return input; // Explicit event pulse or a held effectful sample.
    };
    std::vector<OperationId> dead;
    for (const auto op : topo) {
        const auto bits = demand[op];
        if (!bits) { dead.push_back(op); continue; }
        const std::vector<ValueId> oldArgs(graph.opOperands(op).begin(), graph.opOperands(op).end());
        const std::vector<ValueId> oldResults(graph.opResults(op).begin(), graph.opResults(op).end());
        const unsigned originalRegion = bits & 1 ? 0 : bits & 2 ? 1 : 2;
        // Clone before editing the original operand vector.
        for (unsigned region = 0; region < 3; ++region) if ((bits & (1u << region)) && region != originalRegion) {
            std::vector<ValueId> args;
            for (const auto input : oldArgs) args.push_back(resolve(input, region));
            const auto clone = cloneOperation(graph, op, args, owners[region]);
            const auto results = graph.opResults(clone);
            for (std::size_t i = 0; i < results.size(); ++i) variants[oldResults[i]][region] = results[i];
        }
        std::vector<ValueId> args;
        for (std::size_t slot = 0; slot < oldArgs.size(); ++slot)
            args.push_back(resolve(oldArgs[slot], slot == 0 && eventOperand(op) ? 1 : originalRegion));
        rewirePartitionOperands(graph, op, args);
        graph.setAttr(op, kPartition, owners[originalRegion]);
        for (const auto value : oldResults) variants[value][originalRegion] = value;
    }
    for (const auto& port : outputs) graph.bindOutputPort(port.name, resolve(port.value, 2));
    for (const auto& port : inouts) graph.bindInoutPort(port.name, port.in, resolve(port.out, 2), resolve(port.oe, 2));
    for (auto it = dead.rbegin(); it != dead.rend(); ++it) {
        const std::vector<ValueId> results(graph.opResults(*it).begin(), graph.opResults(*it).end());
        graph.eraseOp(*it);
        for (const auto value : results) graph.eraseValue(value);
    }
}

SplitEventOutputPass::SplitEventOutputPass(SplitEventOutputOptions options)
    : core::Pass("split-event-output", "split-event-output", "Extract Event and Output cones on GRH"),
      options_(std::move(options)) {}

core::PassResult SplitEventOutputPass::run() {
    core::PassResult result;
    Graph* graph = nullptr;
    try {
        graph = &partitionGraph(design(), options_.top, session());
        const auto phase = simulationStage(*graph);
        if (phase != "converted" || isEventFreeModel(*graph))
            throw std::invalid_argument("Event/Output extraction requires a converted general-event model");
        assignPhaseOwners(*graph, true, result.changed);
        graph->setMetadata("grhsim.eventOutputSplit", true);
        verifyPartitionResult(*graph, session());
    } catch (const std::exception& exception) {
        if (graph && result.changed) markExecutionFailed(*graph, id());
        error(exception.what(), graph ? graph->symbol() : std::string{});
        result.failed = true;
    }
    return result;
}

}
