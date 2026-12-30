#include "transform/grhsim/validation.hpp"

#include "../constant_index.hpp"
#include "core/detail/attribute_keys.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "event-partition.hpp"

#include <algorithm>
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

    struct OwnerHash {
        std::size_t operator()(StringListView path) const
        {
            std::size_t hash = 0;
            for (const auto component : path) slang::hash_combine(hash, component);
            return hash;
        }
    };

    struct OwnerEqual {
        bool operator()(StringListView left, StringListView right) const
        {
            return sameOwner(left, right);
        }
    };

    std::string partitionTopology(const Graph& graph, bool partitionedCompute, bool activityPartitioned)
    {
        const auto operations = graph.operations();
        uint32_t last = 0;
        for (const auto op : operations) last = std::max(last, op.index);
        std::vector<std::size_t> positions(static_cast<std::size_t>(last) + 1);
        std::vector<StringListView> owners;
        owners.reserve(operations.size());
        std::map<int64_t, std::size_t> effects;
        for (const auto op : graph.operations()) {
            positions[op.index] = owners.size();
            const auto owner = ownerAttribute(graph, op);
            owners.push_back(owner.value_or(StringListView{}));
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
                if (!owners[source].empty() && owners[source][0] == owners[target][0])
                    edges.emplace_back(source, target);
            }
        }
        std::optional<std::size_t> previous;
        for (const auto& [order, current] : effects) {
            if (previous) edges.emplace_back(*previous, current);
            previous = current;
        }
        const auto acyclic = [&](std::size_t count, bool quotient, const auto& nodeOf) {
            // Count repeated operand edges on both sides rather than
            // allocating a tree node for every distinct graph edge.
            std::vector<std::size_t> offsets(count + 1), degree(count), ready;
            ready.reserve(count);
            for (const auto& [source, target] : edges) {
                const auto from = nodeOf(source), to = nodeOf(target);
                if (quotient && from == to) continue;
                ++offsets[from + 1];
                ++degree[to];
            }
            for (std::size_t i = 1; i < offsets.size(); ++i) offsets[i] += offsets[i - 1];
            auto cursor = offsets;
            std::vector<std::size_t> successors(offsets.back());
            for (const auto& [source, target] : edges) {
                const auto from = nodeOf(source), to = nodeOf(target);
                if (quotient && from == to) continue;
                successors[cursor[from]++] = to;
            }
            for (std::size_t i = 0; i < count; ++i) if (!degree[i]) ready.push_back(i);
            for (std::size_t i = 0; i < ready.size(); ++i)
                for (auto edge = offsets[ready[i]]; edge < offsets[ready[i] + 1]; ++edge)
                    if (--degree[successors[edge]] == 0) ready.push_back(successors[edge]);
            return ready.size() == count;
        };
        if (!acyclic(owners.size(), false, [](std::size_t op) { return op; }))
            return "Cyclic computation or effect-order dependencies";
        if (!partitionedCompute) return {};

        slang::flat_hash_map<StringListView, std::size_t, OwnerHash, OwnerEqual> indices;
        std::vector<std::size_t> quotient(owners.size());
        for (std::size_t i = 0; i < owners.size(); ++i)
            quotient[i] = indices.try_emplace(owners[i], indices.size()).first->second;
        if (!acyclic(indices.size(), true, [&](std::size_t op) { return quotient[op]; }))
            return "Cyclic virtual partition dependencies";

        const auto metadata = graph.metadata(kComputePartitionOrder);
        const auto* order = metadata ? std::get_if<std::vector<std::string>>(&*metadata) : nullptr;
        if (!order) return "Partitioned Compute requires its ordered supernodes";
        std::unordered_map<std::string_view, std::size_t> ordinals;
        ordinals.reserve(order->size());
        for (std::size_t ordinal = 0; ordinal < order->size(); ++ordinal)
            if (!ordinals.emplace((*order)[ordinal], ordinal).second)
                return "Duplicate Compute supernode in partition order";
        std::vector<bool> used(order->size());
        const auto noOrdinal = order->size();
        std::vector<std::size_t> opOrdinals(owners.size(), noOrdinal);
        for (std::size_t i = 0; i < owners.size(); ++i) {
            if (owners[i].size() != 3 || owners[i][0] != "compute") continue;
            const auto found = ordinals.find(owners[i][1]);
            if (found == ordinals.end())
                return "Compute supernode missing from partition order: " + std::string(owners[i][1]);
            opOrdinals[i] = found->second;
            used[found->second] = true;
        }
        if (std::ranges::find(used, false) != used.end())
            return "Unknown Compute supernode in partition order";
        for (const auto& [source, target] : edges) {
            const auto from = opOrdinals[source], to = opOrdinals[target];
            if (from != noOrdinal && to != noOrdinal && from > to)
                return "Compute partition order contradicts a dependency";
        }
        if (activityPartitioned) {
            for (const auto key : {kActivityDataEdges, kActivityDependencyEdges}) {
                const auto recorded = graph.metadata(key);
                const auto* links = recorded ? std::get_if<std::vector<int64_t>>(&*recorded) : nullptr;
                if (!links || links->size() % 2) return "Invalid frozen Activity partition edges";
                for (std::size_t i = 0; i < links->size(); i += 2) {
                    const auto from = (*links)[i], to = (*links)[i + 1];
                    if (from < 0 || from >= to || static_cast<std::size_t>(to) >= order->size())
                        return "Frozen Activity partition edges contradict the partition order";
                }
            }
        }
        return {};
    }

}

bool isEventFreeModel(const core::Graph& graph)
{
    return graph.metadata("grhsim.model") == std::optional<core::AttributeValue>(std::string("single-clock"));
}

bool isStaticFireConstant(const core::Graph& graph, core::OperationId op)
{
    using namespace core;
    if (graph.opKind(op) != dialect::grh::op::constant) return false;
    const auto results = graph.opResults(op);
    if (results.size() != 1) return false;
    const auto value = results.front();
    if (graph.valueType(value) != ValueType::Logic || graph.valueWidth(value) != 1 ||
        graph.valueDomain(value) != LogicDomain::TwoState || !graph.valueShape(value).empty()) return false;
    const auto users = graph.valueUsers(value);
    if (users.empty() || !std::ranges::all_of(users, [&](const auto& user) {
        if (user.operandIndex != 0) return false;
        const auto kind = graph.opKind(user.operation);
        return (dialect::grhsim::isWriter(kind) && kind != dialect::grhsim::op::latchWritePort) ||
               kind == dialect::grhsim::op::systemTask || kind == dialect::grhsim::op::dpicCall;
    })) return false;
    const auto opSymbol = graph.operationSymbol(op);
    const auto valueSymbol = graph.valueSymbol(value);
    if (graph.isDeclaredSymbol(opSymbol) || graph.isDeclaredSymbol(valueSymbol) || graph.valueIsInput(value) ||
        graph.valueIsOutput(value) || graph.valueIsInout(value) || !graph.opSemanticIds(op).empty() ||
        !graph.valueSemanticIds(value).empty() || !graph.semanticBindingsForValue(value).empty() ||
        !graph.semanticBoundaryUsesForValue(value).empty()) return false;
    for (const auto& group : graph.generateGroups())
        if (std::ranges::find(group.symbols, opSymbol) != group.symbols.end() ||
            std::ranges::find(group.symbols, valueSymbol) != group.symbols.end()) return false;
    return ::wolvrix::lib::transform::detail::constantIndex(graph, value) == 1;
}

std::string simulationStage(const core::Graph& graph)
{
    if (graph.metadata(kExecutionFailed)) throw std::invalid_argument("Incomplete GrhSIM execution transformation");
    if (graph.metadata("grhsim.commitPartitioned") || graph.metadata("grhsim.computeCommitSplit") ||
        graph.metadata("grhsim.computePartitioned") ||
        (graph.metadata(kActivityPartitioned) && !graph.metadata(kEventActivity)))
        throw std::invalid_argument("Legacy event checkpoint requires regeneration from pre_partition");
    if (graph.metadata(kEventFreeActivityPartitioned)) {
        if (!isEventFreeModel(graph) || graph.metadata(kActivityPartitioned) ||
            graph.metadata(kNbaPartitioned) || graph.metadata(kEventActivity) ||
            graph.metadata("grhsim.eventOutputSplit") || !graph.metadata("grhsim.logicDomain"))
            throw std::invalid_argument("Invalid event-free activity partition checkpoint");
        return "event-free-activity-partitioned";
    }
    if (graph.metadata(kNbaPartitioned)) return "nba-partitioned";
    if (graph.metadata(kActivityPartitioned)) return "activity-partitioned";
    if (graph.metadata("grhsim.eventOutputSplit")) return "event-output-split";
    if (graph.metadata("grhsim.logicDomain")) return "converted";
    return {};
}

void markExecutionFailed(core::Graph& graph, std::string_view pass)
{
    graph.setMetadata(kExecutionFailed, std::string(pass));
}

std::string detail::verifyGraph(const core::Graph& graph, bool eventPartitionsRecorded)
{
    using namespace core;
    std::string stage;
    try {
        stage = simulationStage(graph);
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
    if (stage.empty()) return "Run grh-to-grhsim before simulation optimizations";
    // Only a root owner can also be a container under the depth rules below.
    bool hasComputeRoot = false;
    std::unordered_map<OperationId, std::unordered_set<int64_t>, OperationIdHash> writerOrders;
    std::unordered_map<OperationId, StringListView, OperationIdHash> stateWriterOwners;
    struct ResetWriter {
        std::string_view supernode;
        int64_t order;
    };
    std::unordered_map<OperationId, ResetWriter, OperationIdHash> stateResetWriters;
    std::unordered_map<std::string_view, std::pair<ValueId, bool>> resetGroupKeys;
    const bool eventActivity = graph.metadata(kEventActivity).has_value();
    if (eventActivity && stage != "activity-partitioned" && stage != "nba-partitioned")
        return "Event Activity graph has an incompatible partition stage";
    if (stage == "nba-partitioned" && !eventActivity)
        return "NBA partition requires event Activity partitioning";
    const bool singleClock = isEventFreeModel(graph);
    if (singleClock && stage != "converted" && stage != "event-free-activity-partitioned")
        return "Single-clock model has an incompatible partition stage";
    std::unordered_set<OperationId, OperationIdHash> staticFire;
    if (stage == "event-free-activity-partitioned") {
        for (const auto op : graph.operations()) {
            if (graph.opKind(op) == dialect::grh::op::constant && !ownerAttribute(graph, op) &&
                isStaticFireConstant(graph, op)) staticFire.insert(op);
        }
    }
    const bool activityPartitioned = stage == "event-free-activity-partitioned" || graph.metadata(kActivityPartitioned).has_value();
    const bool partitionedCompute = activityPartitioned;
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
        if (singleClock && (kind == dialect::grhsim::op::edgeDetect || kind == dialect::grhsim::op::latchWritePort ||
            kind == dialect::grh::op::latch))
            return "Event-free model contains an edge detector or a level-sensitive state";
        const auto* definition = findOpDefinition(kind);
        if (!definition || (definition->dialect != "grh" && definition->dialect != "grhsim"))
            return "Simulation pipeline cannot process " + std::string(toString(kind));
        if (kind != dialect::grhsim::op::systemTask && has(op, dialect::grhsim::kLiteralFormat))
            return "Literal task format belongs only to grhsim.systemTask";
        if (kind != dialect::grhsim::op::systemTask && kind != dialect::grhsim::op::systemFunction &&
            has(op, dialect::grhsim::kHierScope))
            return "hierScope belongs only to grhsim.systemTask or grhsim.systemFunction";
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
        if (stage == "converted" && owner) return "Converted graph already has partition owners";
        if (stage != "converted" && !declaration && (!owner || owner->empty()) && !staticFire.contains(op))
            return "Partitioned graph has an executable op without an owner";
        if (owner)
        {
            if (declaration) return "Shared declarations have no partition owner";
            const auto root = (*owner)[0];
            const bool compute = root == "compute";
            if (singleClock && !compute && root != "output")
                return "Single-clock model has an Event or Commit partition owner";
            if (!compute && root != "event" && root != "output" && root != "nba")
                return "Unknown virtual partition root";
            const std::size_t ownerSize = compute && partitionedCompute ? 3 : 1;
            if (owner->size() != ownerSize)
                return "Invalid partition owner depth";
            for (const auto component : *owner)
                if (component.empty()) return "Empty virtual partition key";
            if (compute && owner->size() == 1) hasComputeRoot = true;

            if (kind == dialect::grhsim::op::edgeDetect && root != "event")
                return "edgeDetect must belong to Event";
            const bool writer = dialect::grhsim::isWriter(kind);
            if (root == "nba" && (!eventActivity || (!writer && kind != dialect::grh::op::constant)))
                return "NBA accepts only design state writes and their constants";
            if (writer && !compute && root != "nba")
                return "Design state writer has the wrong phase owner";
            const bool resetGroup = singleClock && activityPartitioned && compute &&
                                    (*owner)[1].starts_with(kResetPartitionPrefix);
            if (resetGroup) {
                const auto reset = core::readAttribute<std::string>(graph, op, "firrtl.resetWriter");
                if (!writer || (reset != "sync" && reset != "async"))
                    return "Reset supernode requires a FIRRTL reset writer";
                const auto target = dialect::grhsim::writerTarget(graph, op);
                const auto order = core::readAttribute<int64_t>(graph, op, "writerOrder").value();
                if (!stateResetWriters.try_emplace(target, ResetWriter{(*owner)[1], order}).second)
                    return "Design state has multiple separated reset writers";
                const std::pair key{graph.opOperands(op)[1], reset == "async"};
                const auto [saved, inserted] = resetGroupKeys.try_emplace((*owner)[1], key);
                if (!inserted && saved->second != key)
                    return "Reset supernode has inconsistent enable or reset type";
            } else if (writer && activityPartitioned && !eventActivity) {
                const auto target = dialect::grhsim::writerTarget(graph, op);
                const auto [first, inserted] = stateWriterOwners.try_emplace(target, *owner);
                if (!inserted && !sameOwner(first->second, *owner))
                    return "Writers to one state must share an Activity node";
            }

            const bool external = operationEffect(graph, op) == OpEffect::External;
            const bool sample = core::readAttribute<bool>(graph, op, "grhsim.sampleBoundary").value_or(false);
            const auto effectOrder = core::readAttribute<int64_t>(graph, op, "grhsim.effectOrder");
            if (external && (!compute || !effectOrder))
                return "External effects require an ordered Compute owner";
            if (effectOrder && (*effectOrder < 0 || !external || !effectOrders.insert(*effectOrder).second))
                return "Invalid effect ordering annotation";
            if (sample && (!external || graph.opResults(op).empty()))
                return "Sample boundary requires an effectful Compute result";

            for (const auto input : graph.opOperands(op)) {
                const auto producer = graph.valueDef(input);
                if (!producer) continue;
                const auto source = pathOf(producer);
                if (source.empty() && staticFire.contains(producer)) continue;
                if (source.empty()) return "Executable value depends on an unowned producer";
                if (source[0] == root) continue;
                if (source[0] == "event" && dialect::grhsim::isFire(graph, input)) continue;
                if (source[0] == "compute" && root == "nba") continue;
                if (source[0] == "compute" &&
                    core::readAttribute<bool>(graph, producer, "grhsim.sampleBoundary").value_or(false))
                    continue;
                return "Invalid dependency between simulation phases";
            }
        }
        if (definition->dialect == "grhsim")
            for (const auto key : {"eventEdge", "clkPolarity", "event_edges", "TriggerSpec", "triggerMode"})
                if (has(op, key)) return "Converted op retains a raw event/trigger annotation";
    }
    if (stage != "converted") {
        // Owner shape above allows only Compute leaves to have parents.
        // Their depth is uniform, so only a depth-one Compute owner could
        // also be a container for another executable operation.
        if (partitionedCompute && hasComputeRoot)
            return "Partition container also directly owns executable operations";
        const auto validOutput = [&](ValueId value) {
            const auto op = graph.valueDef(value);
            return !op || sameOwner(pathOf(op), Owner{"output"}) ||
                core::readAttribute<bool>(graph, op, "grhsim.sampleBoundary").value_or(false) ||
                (sameOwner(pathOf(op), Owner{"event"}) && dialect::grhsim::isFire(graph, value));
        };
        for (const auto& port : graph.outputPorts()) if (!validOutput(port.value)) return "Top output was not extracted to Output";
        for (const auto& port : graph.inoutPorts())
            if (!validOutput(port.out) || !validOutput(port.oe)) return "Top inout was not extracted to Output";
        if (const auto problem = partitionTopology(graph, partitionedCompute, activityPartitioned); !problem.empty()) return problem;
        if (eventActivity && !eventPartitionsRecorded)
            if (const auto problem = detail::verifyEventPartitions(graph); !problem.empty()) return problem;
        if (!stateResetWriters.empty()) {
            const auto order = std::get<std::vector<std::string>>(*graph.metadata(kComputePartitionOrder));
            std::unordered_map<std::string_view, std::size_t> ordinals;
            for (std::size_t i = 0; i < order.size(); ++i) ordinals.emplace(order[i], i);
            for (const auto& [state, reset] : stateResetWriters) {
                if (reset.order != *std::ranges::max_element(writerOrders.at(state)))
                    return "Separated reset writer must have the last writer priority";
                if (const auto ordinary = stateWriterOwners.find(state); ordinary != stateWriterOwners.end() &&
                    ordinals.at(ordinary->second[1]) >= ordinals.at(reset.supernode))
                    return "Reset supernode must follow the ordinary writers to its state";
            }
        }
    }
    return {};
}

std::string verifyGraph(const core::Graph& graph)
{
    return detail::verifyGraph(graph, false);
}

} // namespace wolvrix::lib::transform::grhsim
