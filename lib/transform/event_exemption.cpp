#include "transform/event_exemption.hpp"

#include "core/attributes.hpp"
#include "core/detail/attribute_keys.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include "slang/numeric/SVInt.h"

#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform {
namespace {
using namespace core;
namespace grh = dialect::grh;

const bool registeredClockGateAttribute = [] {
    constexpr std::string_view keys[]{kFirrtlClockGate};
    core::detail::registerAttributeKeys(keys);
    return true;
}();

bool scalarBit(const Graph& graph, ValueId value) {
    return value && graph.valueType(value) == ValueType::Logic && graph.valueWidth(value) == 1 &&
           graph.valueShape(value).empty();
}

std::unordered_set<ValueId, ValueIdHash> externalInputBridges(const Graph& graph) {
    std::unordered_set<ValueId, ValueIdHash> result;
    const auto metadata = graph.metadata("firrtl.externalInstanceInputPorts");
    if (!metadata) return result;
    if (const auto* ports = std::get_if<std::vector<std::string>>(&*metadata)) {
        for (const auto& port : *ports) {
            const auto value = graph.findValue(port);
            if (value) result.insert(value);
        }
    }
    return result;
}

ValueId bypassInputBridge(const Graph& graph, const std::unordered_set<ValueId, ValueIdHash>& ports, ValueId value) {
    if (!ports.contains(value)) return value;
    const auto definition = graph.valueDef(value);
    if (!definition || graph.opKind(definition) != grh::op::assign) return value;
    const auto operands = graph.opOperands(definition);
    if (operands.size() != 1 || !graph.sameValueType(value, operands.front())) return value;
    return operands.front();
}

ValueId inlineGateInputs(Graph& graph, const std::unordered_set<ValueId, ValueIdHash>& ports, ValueId gate) {
    const auto source = bypassInputBridge(graph, ports, gate);
    if (source != gate) return source;
    const auto definition = graph.valueDef(gate);
    if (!definition || !graph.valueSemanticIds(gate).empty()) return gate;
    const auto kind = graph.opKind(definition);
    if (kind != grh::op::bitOr && kind != grh::op::logicOr) return gate;
    const auto operands = graph.opOperands(definition);
    if (operands.size() != 2) return gate;
    const auto enable = bypassInputBridge(graph, ports, operands[0]);
    const auto testEnable = bypassInputBridge(graph, ports, operands[1]);
    if (enable == operands[0] && testEnable == operands[1]) return gate;
    const auto combined = graph.createTemporaryOperation(kind);
    const auto value = graph.createTemporaryValue(graph.valueLogicalType(gate));
    graph.addOperand(combined, enable);
    graph.addOperand(combined, testEnable);
    graph.addResult(combined, value);
    graph.copyOpSrcLoc(combined, graph, definition);
    return value;
}

enum class ClockSource { Unknown, Low, High, Root };

struct ClockPath {
    ClockSource source = ClockSource::Unknown;
    std::vector<ValueId> gates;

    bool stationary() const { return source == ClockSource::Low || source == ClockSource::High; }
};

// Resolve fixed levels and positive root-clock gates before mutation.
// Other sources use the unconditional root step.
class ClockGates {
public:
    ClockGates(const Graph& graph, ValueId root) : graph_(graph), root_(root) {}

    const ClockPath& resolve(ValueId value) {
        if (const auto found = gates_.find(value); found != gates_.end()) return found->second;
        if (!visiting_.insert(value).second) throw std::invalid_argument("cycle in FIRRTL clock expression");
        auto result = classify(value);
        visiting_.erase(value);
        return gates_.emplace(value, std::move(result)).first->second;
    }
private:
    static ClockPath inverted(const ClockPath& path) {
        if (!path.stationary()) return {};
        return {path.source == ClockSource::Low ? ClockSource::High : ClockSource::Low, {}};
    }

    ClockPath classify(ValueId value) {
        if (value == root_) return {ClockSource::Root, {}};
        const auto def = graph_.valueDef(value);
        if (!def || !scalarBit(graph_, value)) return {};
        const auto args = graph_.opOperands(def);
        const auto kind = graph_.opKind(def);
        if (kind == grh::op::constant) {
            const auto literal = readAttribute<std::string>(graph_, def, "constValue");
            if (!literal) return {};
            const auto bits = slang::SVInt::fromString(*literal);
            if (bits.hasUnknown()) return {};
            return {bits == 0 ? ClockSource::Low : ClockSource::High, {}};
        }
        if (args.empty() || !scalarBit(graph_, args[0])) return {};
        if (args.size() == 1) {
            if (kind == grh::op::assign) return resolve(args[0]);
            if (kind == grh::op::bitNot || kind == grh::op::logicNot) return inverted(resolve(args[0]));
            return {};
        }
        if (kind == grh::op::mux && args.size() == 3) {
            const auto& select = resolve(args[0]);
            if (select.stationary()) return resolve(args[select.source == ClockSource::High ? 1 : 2]);
            return {};
        }
        if (args.size() != 2 || !scalarBit(graph_, args[1])) return {};
        const bool andGate = kind == grh::op::bitAnd || kind == grh::op::logicAnd;
        const bool orGate = kind == grh::op::bitOr || kind == grh::op::logicOr;
        const bool compare = kind == grh::op::eq || kind == grh::op::ne;
        if (!andGate && !orGate && !compare) return {};
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& side = resolve(args[i]);
            const auto other = args[1 - i];
            if (!side.stationary()) continue;
            if (andGate) return side.source == ClockSource::Low ? side : resolve(other);
            if (orGate) return side.source == ClockSource::High ? side : resolve(other);
            const bool identity = (side.source == ClockSource::High) == (kind == grh::op::eq);
            return identity ? resolve(other) : inverted(resolve(other));
        }
        if (andGate) {
            for (std::size_t i = 0; i < 2; ++i) {
                const auto& side = resolve(args[i]);
                if (side.source != ClockSource::Root) continue;
                auto path = side;
                path.gates.push_back(args[1 - i]);
                return path;
            }
        }
        return {};
    }

    const Graph& graph_;
    ValueId root_;
    std::unordered_map<ValueId, ClockPath, ValueIdHash> gates_;
    std::unordered_set<ValueId, ValueIdHash> visiting_;
};

struct Consumer {
    OperationId op;
    std::size_t eventStart;
    ValueId gatedClock;
};

struct ConsumerCounts {
    std::size_t writers = 0;
    std::size_t asyncWriters = 0;
    std::size_t gatedWriters = 0;
    std::size_t foldedWriters = 0;
};

std::vector<Consumer> collectConsumers(const Graph& graph, ClockGates& gates, ConsumerCounts& counts) {
    std::vector<Consumer> consumers;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == grh::op::instance || kind == grh::op::blackbox)
            throw std::invalid_argument("expected a flattened top and bound external models: " + graph.operationDisplayName(op));
        if (kind == grh::op::latchWritePort)
            throw std::invalid_argument("level-sensitive writer in single-clock model: " + graph.operationDisplayName(op));
        const bool writer = grh::isRegisterWritePortKind(kind);
        if (!writer && kind != grh::op::dpicCall && kind != grh::op::systemTask) continue;
        const auto edges = readAttribute<std::vector<std::string>>(graph, op, "eventEdge");
        if (!writer && (!edges || edges->empty())) continue;
        const auto args = graph.opOperands(op);
        const auto fail = [&](std::string message) {
            auto context = graph.operationDisplayName(op);
            if (const auto state = readAttribute<std::string>(graph, op, "regSymbol")) context += " for " + *state;
            if (const auto loc = graph.opSrcLoc(op); loc && !loc->file.empty())
                context += " at " + loc->file + ":" + std::to_string(loc->line);
            throw std::invalid_argument(context + ": " + message);
        };
        if (!edges || edges->empty() || edges->size() >= args.size()) fail("invalid eventEdge tail");
        const auto start = args.size() - edges->size();
        ValueId gatedClock;
        if (writer) {
            const auto slot = [&](std::string_view key) -> std::optional<int64_t> {
                const auto attr = graph.opAttrRange(op).find(key);
                if (!attr) return std::nullopt;
                const auto number = attr->value().get<int64_t>();
                if (!number) fail("expected an integer slot for " + std::string(key));
                return *number;
            };
            const auto clock = slot("firrtl.clockOperand");
            const auto reset = slot("firrtl.asyncResetOperand");
            const auto validSlot = [&](int64_t slot) {
                return slot >= 0 && static_cast<std::size_t>(slot) >= start &&
                       static_cast<std::size_t>(slot) < args.size() && scalarBit(graph, args[slot]);
            };
            if (!clock || !validSlot(*clock)) fail("missing or invalid firrtl.clockOperand (event tail starts at " +
                                                  std::to_string(start) + ")");
            if ((*edges)[*clock - start] != "posedge")
                fail("unsupported clock edge at firrtl.clockOperand " + std::to_string(*clock));
            if (reset && (!validSlot(*reset) || *reset == *clock || (*edges)[*reset - start] != "posedge"))
                fail("invalid firrtl.asyncResetOperand " + std::to_string(*reset));
            if (edges->size() != (reset ? 2u : 1u)) fail("event tail not covered by firrtl.clockOperand and firrtl.asyncResetOperand");
            const auto resetKind = readAttribute<std::string>(graph, op, "firrtl.resetWriter");
            if (resetKind && (*resetKind != "async" && *resetKind != "sync")) fail("unknown firrtl.resetWriter");
            if (resetKind && (*resetKind == "async") != reset.has_value()) fail("firrtl.resetWriter disagrees with reset event slot");
            const auto clockValue = args[*clock];
            const auto& gate = gates.resolve(clockValue);
            // An independent asynchronous reset is sampled on every root
            // clock edge, including an edge while the local clock is gated.
            if ((gate.stationary() || !gate.gates.empty()) && !(resetKind && *resetKind == "async"))
                gatedClock = clockValue;
            ++counts.writers;
            counts.asyncWriters += reset.has_value();
            counts.gatedWriters += static_cast<bool>(gatedClock);
            counts.foldedWriters += gate.source == ClockSource::Unknown;
        }
        consumers.push_back({op, start, gatedClock});
    }
    return consumers;
}
} // namespace

EventExemptionPass::EventExemptionPass(EventExemptionOptions options)
    : core::Pass("event-exemption", "event-exemption", "Strip FIRRTL events for single-clock simulation"),
      options_(std::move(options)) {}

core::PassResult EventExemptionPass::run() {
    core::Graph* graph = nullptr;
    try {
        auto top = options_.top;
        if (top.empty() && design().topGraphs().size() == 1) top = design().topGraphs().front();
        graph = design().findGraph(top);
        if (!graph || !graph->metadata("firrtl.version")) throw std::invalid_argument("select a FIRRTL top graph");
        const auto clock = graph->inputPortValue(options_.clockPort);
        const auto reset = graph->inputPortValue(options_.resetPort);
        if (!scalarBit(*graph, clock) || !scalarBit(*graph, reset) || clock == reset)
            throw std::invalid_argument("expected distinct scalar clock and reset input ports");
        if (graph->metadata("grhsim.model") || graph->metadata("grhsim.logicDomain"))
            throw std::invalid_argument("event-exemption requires a base FIRRTL graph");
        ClockGates gates(*graph, clock);
        ConsumerCounts counts;
        const auto consumers = collectConsumers(*graph, gates, counts);
        const auto bridgeInputs = externalInputBridges(*graph);
        std::unordered_map<ValueId, ValueId, ValueIdHash> inlinedGates;
        const auto constantBit = [&](bool bit) {
            const auto literal = graph->createTemporaryOperation(grh::op::constant);
            const auto value = graph->createTemporaryValue({ValueType::Logic, 1, false});
            graph->addResult(literal, value);
            graph->setAttr(literal, "constValue", std::string(bit ? "1'h1" : "1'h0"));
            return value;
        };
        const auto one = consumers.empty() ? ValueId{} : constantBit(true);
        ValueId zero;
        for (const auto& [op, start, gatedClock] : consumers) {
            if (gatedClock) {
                auto enable = graph->opOperands(op)[0];
                const auto& path = gates.resolve(gatedClock);
                if (path.stationary()) {
                    if (!zero) zero = constantBit(false);
                    enable = zero;
                }
                for (const auto gate : path.gates) {
                    // The flattened port copies carried clock inputs across the model boundary.
                    // The register write can use the parent signals directly.
                    const auto [input, inserted] = inlinedGates.try_emplace(gate, gate);
                    if (inserted && !bridgeInputs.empty()) input->second = inlineGateInputs(*graph, bridgeInputs, gate);
                    const auto guard = graph->createTemporaryOperation(grh::op::bitAnd);
                    const auto guarded = graph->createTemporaryValue(graph->valueLogicalType(enable));
                    graph->addOperand(guard, enable);
                    graph->addOperand(guard, input->second);
                    graph->addResult(guard, guarded);
                    // Operand 1 is the outer clock condition for partitioning.
                    graph->setAttr(guard, kFirrtlClockGate, true);
                    graph->copyOpSrcLoc(guard, *graph, op);
                    graph->setOpSemanticIds(guard, graph->opSemanticIds(op));
                    enable = guarded;
                }
                graph->replaceOperand(op, 0, enable);
            }
            // Remove old SemanticBoundaryUse entries along with the slots.
            while (graph->opOperands(op).size() > start)
                graph->eraseOperand(op, graph->opOperands(op).size() - 1);
            graph->addOperand(op, one);
            graph->setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
            graph->setAttr(op, "firrtl.eventExempt", true);
            graph->eraseAttr(op, "firrtl.clockOperand");
            graph->eraseAttr(op, "firrtl.asyncResetOperand");
            if (graph->opAttrRange(op).find("clkPolarity")) graph->setAttr(op, "clkPolarity", std::string("posedge"));
        }
        graph->setMetadata("grhsim.model", std::string("single-clock"));
        graph->setMetadata("grhsim.clockPort", options_.clockPort);
        graph->setMetadata("grhsim.resetPort", options_.resetPort);
        logInfo("event-exempt consumers=" + std::to_string(consumers.size()) +
                " writers=" + std::to_string(counts.writers) +
                " async-writers=" + std::to_string(counts.asyncWriters) +
                " gate-qualified-writers=" + std::to_string(counts.gatedWriters) +
                " folded-clock-writers=" + std::to_string(counts.foldedWriters));
        return {true, false, {}};
    } catch (const std::exception& ex) {
        error(ex.what(), graph ? graph->symbol() : std::string{});
        return {false, true, {}};
    }
}
} // namespace wolvrix::lib::transform
