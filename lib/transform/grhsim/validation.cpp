#include "transform/grhsim/validation.hpp"

#include "core/detail/attribute_keys.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::grhsim {
namespace {
    using namespace core;

    constexpr std::string_view kExecutionFailed = "grhsim.executionFailed";

    const bool registeredWorkflowKeys = [] {
        constexpr std::string_view keys[]{
            "grhsim.effectOrder",
            "grhsim.hoistEnable",
            "grhsim.nodeClone",
            kPartition,
        };
        core::detail::registerAttributeKeys(keys);
        return true;
    }();

    using Owner = std::vector<std::string>;

    std::optional<StringListView> ownerAttribute(const Graph& graph, OperationId op)
    {
        for (const auto entry : graph.opAttrRange(op))
            if (entry.key() == kPartition) {
                if (const auto owner = entry.value().get<Owner>()) return owner;
                throw std::invalid_argument("Wrong attribute type: " + std::string(kPartition));
            }
        return std::nullopt;
    }

    template <typename Left, typename Right>
    bool sameOwner(const Left& left, const Right& right)
    {
        if (left.size() != right.size()) return false;
        for (std::size_t i = 0; i < left.size(); ++i) if (left[i] != right[i]) return false;
        return true;
    }

    Owner copyOwner(StringListView path)
    {
        Owner result;
        result.reserve(path.size());
        for (const auto component : path) result.emplace_back(component);
        return result;
    }

    std::string partitionTopology(const Graph& graph)
    {
        const auto operations = graph.operations();
        uint32_t last = 0;
        for (const auto op : operations) last = std::max(last, op.index);
        std::vector<std::size_t> positions(static_cast<std::size_t>(last) + 1);
        std::vector<StringListView> owners;
        owners.reserve(operations.size());
        std::map<int64_t, std::size_t> effects;
        bool hasSupernodes = false;
        for (const auto op : graph.operations()) {
            positions[op.index] = owners.size();
            const auto owner = ownerAttribute(graph, op);
            owners.push_back(owner.value_or(StringListView{}));
            hasSupernodes |= owner && owner->size() == 4 && (*owner)[1] == "nonsink";
            if (const auto order = core::readAttribute<int64_t>(graph, op, "grhsim.effectOrder")) effects.emplace(*order, positions[op.index]);
        }
        std::vector<std::pair<std::size_t, std::size_t>> edges;
        for (const auto op : graph.operations()) {
            const auto target = positions[op.index];
            if (owners[target].empty()) continue;
            for (const auto input : graph.opOperands(op)) {
                const auto producer = graph.valueDef(input);
                if (!producer) continue;
                const auto source = positions[producer.index];
                // Cross-phase pulses and held samples are protocol boundaries,
                // not same-round combinational dependencies.
                if (!owners[source].empty() && owners[source][0] == owners[target][0]) edges.emplace_back(source, target);
            }
        }
        std::optional<std::size_t> previous;
        for (const auto& [order, current] : effects) {
            if (previous) edges.emplace_back(*previous, current);
            previous = current;
        }
        const auto acyclic = [](std::size_t count, const auto& links) {
            // Count repeated operand edges on both sides rather than
            // allocating a tree node for every distinct graph edge.
            std::vector<std::size_t> offsets(count + 1), degree(count), ready;
            ready.reserve(count);
            for (const auto& [source, target] : links) { ++offsets[source + 1]; ++degree[target]; }
            for (std::size_t i = 1; i < offsets.size(); ++i) offsets[i] += offsets[i - 1];
            auto cursor = offsets;
            std::vector<std::size_t> successors(links.size());
            for (const auto& [source, target] : links) successors[cursor[source]++] = target;
            for (std::size_t i = 0; i < count; ++i) if (!degree[i]) ready.push_back(i);
            for (std::size_t i = 0; i < ready.size(); ++i)
                for (auto edge = offsets[ready[i]]; edge < offsets[ready[i] + 1]; ++edge)
                    if (--degree[successors[edge]] == 0) ready.push_back(successors[edge]);
            return ready.size() == count;
        };
        if (!acyclic(owners.size(), edges)) return "Cyclic computation or effect-order dependencies";
        for (const bool supernodes : {false, true}) {
            // Without a collapsible owner, both quotient graphs are identical.
            if (supernodes && !hasSupernodes) break;
            std::map<Owner, std::size_t> indices;
            std::vector<std::size_t> quotient(owners.size());
            for (std::size_t i = 0; i < owners.size(); ++i) {
                auto key = copyOwner(owners[i]);
                if (supernodes && key.size() == 4 && key[1] == "nonsink") key.resize(3);
                quotient[i] = indices.emplace(std::move(key), indices.size()).first->second;
            }
            std::vector<std::pair<std::size_t, std::size_t>> links;
            for (const auto& [source, target] : edges)
                if (quotient[source] != quotient[target]) links.emplace_back(quotient[source], quotient[target]);
            if (!acyclic(indices.size(), links)) return "Cyclic virtual partition dependencies";
        }
        return {};
    }

}

std::string simulationStage(const core::Graph& graph)
{
    if (graph.metadata(kExecutionFailed)) throw std::invalid_argument("Incomplete GrhSIM execution transformation");
    if (graph.metadata("grhsim.sinkConfig")) return "sink-partitioned";
    if (graph.metadata("grhsim.nonsinkConfig")) return "nonsink-partitioned";
    if (graph.metadata("grhsim.memMinBytes")) return "nonsink-sink-split";
    if (graph.metadata("grhsim.effectPolicy")) return "event-output-split";
    if (graph.metadata("grhsim.logicDomain")) return "converted";
    return {};
}

void markExecutionFailed(core::Graph& graph, std::string_view pass)
{
    graph.setMetadata(kExecutionFailed, std::string(pass));
}

std::string verifyGraph(const core::Graph& graph)
{
    using namespace core;
    std::string stage;
    try {
        stage = simulationStage(graph);
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
    if (stage.empty()) return "Run grhsim-dialect-translate before simulation optimizations";
    std::set<Owner> leaves;
    std::unordered_map<OperationId, std::unordered_set<int64_t>, OperationIdHash> writerOrders;
    std::map<OperationId, uint32_t, std::function<bool(OperationId, OperationId)>> historyWriters(
        [](OperationId a, OperationId b) { return a.index < b.index; });
    std::set<int64_t> effectOrders;
    const auto pathOf = [&](OperationId op) {
        return ownerAttribute(graph, op).value_or(StringListView{});
    };
    const auto has = [&](OperationId op, std::string_view key) {
        return graph.opAttrRange(op).find(key).has_value();
    };
    for (const OperationId op : graph.operations())
    {
        const OperationKind kind = graph.opKind(op);
        const auto* definition = findOpDefinition(kind);
        if (!definition || (definition->dialect != "grh" && definition->dialect != "grhsim") ||
            kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate)
            return "Simulation pipeline cannot process " + std::string(toString(kind));
        if (kind != dialect::grhsim::op::systemTask && has(op, dialect::grhsim::kLiteralFormat))
            return "Literal task format belongs only to grhsim.systemTask";
        const bool declaration = kind == ::wolvrix::lib::dialect::grh::op::registerDecl || kind == ::wolvrix::lib::dialect::grh::op::latch || kind == ::wolvrix::lib::dialect::grh::op::dpicImport;
        if (kind == ::wolvrix::lib::dialect::grh::op::registerDecl || kind == ::wolvrix::lib::dialect::grh::op::latch)
        {
            if (!has(op, "valueType") || !has(op, "domain") || !has(op, "initSpecKinds"))
                return "Converted state requires explicit type/domain and typed InitSpec";
            ::wolvrix::lib::dialect::grh::stateLogicalType(graph, op);
            ::wolvrix::lib::dialect::grh::stateInitSpec(graph, op);
        }
        if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort ||
            kind == ::wolvrix::lib::dialect::grh::op::systemTask || kind == ::wolvrix::lib::dialect::grh::op::systemFunction || kind == ::wolvrix::lib::dialect::grh::op::dpicCall ||
            kind == ::wolvrix::lib::dialect::grh::op::instance || kind == ::wolvrix::lib::dialect::grh::op::xmrRead || kind == ::wolvrix::lib::dialect::grh::op::xmrWrite || kind == ::wolvrix::lib::dialect::grh::op::blackbox)
            return "Incomplete conversion or non-flat GrhSIM graph";
        if (dialect::grhsim::isWriter(kind)) {
            const auto order = core::readAttribute<int64_t>(graph, op, "writerOrder");
            if (!order || *order < 0) return "Write requires nonnegative writerOrder";
            const auto target = dialect::grhsim::writerTarget(graph, op);
            if (!writerOrders[target].insert(*order).second)
                return "Duplicate writerOrder for state '" + graph.operationDisplayName(target) + "'";
        }
        const auto owner = ownerAttribute(graph, op);
        if (stage == "converted" && owner) return "Converted graph must not contain virtual partitions";
        if (stage == "converted" && (kind == dialect::grhsim::op::historyWrite || has(op, "grhsim.history") ||
            has(op, "grhsim.timeslot") || has(op, "grhsim.sampleBoundary")))
            return "Converted graph must not contain extraction histories or boundaries";
        if (stage != "converted" && !declaration && (!owner || owner->empty())) return "Partitioned graph has an executable op without an owner";
        if (owner)
        {
            if (declaration) return "Shared declarations must not have a virtual partition";
            if (owner->empty() || ((*owner)[0] != "general" && (*owner)[0] != "event" && (*owner)[0] != "output"))
                return "Unknown virtual partition root";
            if (stage == "event-output-split" && owner->size() != 1) return "Premature partition refinement";
            if (((*owner)[0] == "event" || (*owner)[0] == "output") && owner->size() != 1)
                return "Event and Output are not refined by General partition passes";
            if (stage == "nonsink-sink-split" && (*owner)[0] == "general" && owner->size() != 2)
                return "Premature General partition refinement";
            if (stage == "nonsink-partitioned" && (*owner)[0] == "general" &&
                owner->size() > 2 && (*owner)[1] != "nonsink")
                return "Premature sink partition refinement";
            if (stage != "event-output-split" && (*owner)[0] == "general" &&
                (owner->size() < 2 || ((*owner)[1] != "nonsink" && (*owner)[1] != "small-sink" && (*owner)[1] != "large-sink")))
                return "Invalid General partition path";
            for (const auto& component : *owner) if (component.empty()) return "Empty virtual partition key";
            leaves.insert(copyOwner(*owner));
            if (stage == "nonsink-partitioned" || stage == "sink-partitioned")
                if ((*owner)[0] == "general" && (*owner)[1] == "nonsink" && owner->size() != 4)
                    return "Nonsink requires supernode and node ownership";
            if (stage == "sink-partitioned" && (*owner)[0] == "general" && (*owner)[1] != "nonsink" && owner->size() != 3)
                return "Sink requires complete group ownership";
            if (kind == dialect::grhsim::op::edgeDetect && !sameOwner(*owner, Owner{"event"})) return "edge-detect must belong to Event";
            if (kind == dialect::grhsim::op::historyWrite) {
                if (!sameOwner(*owner, Owner{"output"})) return "History writes must belong to Output";
                ++historyWriters[dialect::grhsim::writerTarget(graph, op)];
            }
            if (kind == dialect::grhsim::op::systemTask) {
                const auto name = core::readAttribute<std::string>(graph, op, "name").value();
                const auto timeslot = core::readAttribute<std::string>(graph, op, "grhsim.timeslot");
                if (name == "monitor" || name == "strobe") {
                    if (!sameOwner(*owner, Owner{"output"}) || !timeslot ||
                        *timeslot != (core::readAttribute<bool>(graph, op, "eventDriven").value() ? "event" : "change"))
                        return "Timeslot task requires Output and explicit event/change semantics";
                } else if ((*owner)[0] != "general") return "Ordinary task must belong to General";
            }
            if (kind == dialect::grhsim::op::dpiCall || (kind == dialect::grhsim::op::systemFunction && operationEffect(graph, op) != OpEffect::Pure))
                if ((*owner)[0] != "general") return "Effectful samples must execute in General";
            if (dialect::grhsim::isWriter(kind)) {
                if ((*owner)[0] != "general") return "Ordinary writer must belong to General";
                if (core::readAttribute<std::string>(graph, dialect::grhsim::writerTarget(graph, op), "grhsim.history") == "output-end")
                    return "Output history cannot have an ordinary writer";
                if (stage != "event-output-split" && (*owner)[1] !=
                    core::readAttribute<std::string>(graph, dialect::grhsim::writerTarget(graph, op), "grhsim.statePolicy").value_or(""))
                    return "Writer sink ownership disagrees with state policy";
            }
            const auto effectOrder = core::readAttribute<int64_t>(graph, op, "grhsim.effectOrder");
            if (operationEffect(graph, op) == OpEffect::External && (*owner)[0] == "general" && !effectOrder)
                return "General effects require explicit ordering";
            if (operationEffect(graph, op) == OpEffect::External && (*owner)[0] == "general" &&
                owner->size() > 1 && (*owner)[1] != "nonsink")
                return "General effects must remain in nonsink";
            if (effectOrder)
                if (*effectOrder < 0 || operationEffect(graph, op) != OpEffect::External ||
                    (*owner)[0] != "general" || !effectOrders.insert(*effectOrder).second)
                    return "Invalid effect ordering annotation";
            if (core::readAttribute<bool>(graph, op, "grhsim.sampleBoundary").value_or(false) &&
                (operationEffect(graph, op) != OpEffect::External || (*owner)[0] != "general"))
                return "Sample boundary requires an effectful General producer";
            for (const auto input : graph.opOperands(op)) {
                const auto producer = graph.valueDef(input);
                if (!producer) continue;
                const auto& source = pathOf(producer);
                if (source.empty()) return "Executable value depends on an unowned producer";
                if (source[0] != (*owner)[0]) {
                    const bool pulse = source[0] == "event" && dialect::grhsim::isFire(graph, input);
                    const bool sample = source[0] == "general" &&
                        core::readAttribute<bool>(graph, producer, "grhsim.sampleBoundary").value_or(false) &&
                        operationEffect(graph, producer) == OpEffect::External;
                    if (!pulse && !sample) return "Ordinary computation/read crosses Event/General/Output extraction boundary";
                } else if (source[0] == "general" && source.size() > 1 && owner->size() > 1 &&
                           source[1] != "nonsink" && !sameOwner(source, *owner))
                    return "Sink computation escapes its private partition";
            }
        }
        if (stage != "converted" && declaration && (kind == ::wolvrix::lib::dialect::grh::op::registerDecl || kind == ::wolvrix::lib::dialect::grh::op::latch)) {
            if (stage != "event-output-split") {
                const auto policy = core::readAttribute<std::string>(graph, op, "grhsim.statePolicy");
                if (!policy || (*policy != "small-sink" && *policy != "large-sink")) return "State has no small/large policy";
            }
        }
        if (definition->dialect == "grhsim")
            for (const auto key : {"eventEdge", "clkPolarity", "event_edges", "TriggerSpec", "triggerMode"})
                if (has(op, key)) return "Converted op retains a raw event/trigger annotation";
    }
    if (stage != "converted") {
        for (const auto& leaf : leaves) {
            auto parent = leaf;
            while (parent.size() > 1) {
                parent.pop_back();
                if (leaves.contains(parent)) return "Partition container also directly owns executable operations";
            }
        }
        const auto validOutput = [&](ValueId value) {
            const auto op = graph.valueDef(value);
            return !op || sameOwner(pathOf(op), Owner{"output"}) ||
                core::readAttribute<bool>(graph, op, "grhsim.sampleBoundary").value_or(false) ||
                (sameOwner(pathOf(op), Owner{"event"}) && dialect::grhsim::isFire(graph, value));
        };
        for (const auto& port : graph.outputPorts()) if (!validOutput(port.value)) return "Top output was not extracted to Output";
        for (const auto& port : graph.inoutPorts())
            if (!validOutput(port.out) || !validOutput(port.oe)) return "Top inout was not extracted to Output";
        for (const auto op : graph.operations()) {
            if (core::readAttribute<std::string>(graph, op, "grhsim.history") == "output-end") {
                if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerDecl) return "Output history must be a register declaration";
                if (historyWriters[op] != 1) return "Output history must have exactly one output-end writer";
            }
        }
        if (const auto problem = partitionTopology(graph); !problem.empty()) return problem;
    }
    return {};
}

} // namespace wolvrix::lib::transform::grhsim
