#include "transform/grhsim-partition/partition.hpp"

#include "../constant_index.hpp"
#include "../grhsim-simplify/local-rules.hpp"
#include "event-semantic-nodes.hpp"
#include "structure-phases.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/agenda.hpp"
#include "transform/grhsim-partition/decode.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/outer-repcut.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <map>
#include <ostream>
#include <ranges>
#include <stdexcept>
#include <tuple>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace op = dialect::grh::op;

struct Destination {
    NodeId node;
    std::size_t wakes;
    std::size_t values;
};

struct Candidate {
    NodeId producer = noNode;
    std::vector<Destination> destinations;
    std::size_t users = 0;
    std::size_t publishedValues = 0;
    std::size_t members = 0;
    double score = 0;
    bool phaseVisible = false;
};

bool cheapValue(const Graph& graph, ValueId value)
{
    return graph.valueType(value) == ValueType::Logic && graph.valueWidth(value) <= 64 &&
           graph.valueShape(value).empty();
}

bool cheapOperation(const Graph& graph, OperationId operation)
{
    switch (graph.opKind(operation)) {
        case op::assign: case op::sliceStatic: case op::concat:
        case op::bitNot: case op::bitAnd: case op::bitOr: case op::bitXor: case op::bitXnor:
        case op::logicNot: case op::logicAnd: case op::logicOr:
        case op::eq: case op::ne: case op::lt: case op::le: case op::gt: case op::ge:
        case op::add: case op::sub: case op::mux:
            break;
        default:
            return false;
    }
    const auto operands = graph.opOperands(operation);
    return operationEffect(graph, operation) == OpEffect::Pure && operands.size() <= 4 &&
           graph.opResults(operation).size() == 1 &&
           std::ranges::all_of(operands, [&](ValueId value) { return cheapValue(graph, value); }) &&
           cheapValue(graph, graph.opResults(operation).front());
}

bool cheapIndexedStateRead(const Graph& graph, OperationId operation)
{
    if (graph.opKind(operation) != op::registerReadArrayPort)
        return false;
    const auto result = graph.opResults(operation).front();
    if (!cheapValue(graph, result))
        return false;
    const auto state = stateDeclaration(graph, operation);
    if (!state)
        return false;
    const auto type = dialect::grh::stateLogicalType(graph, state);
    const auto indices = graph.opOperands(operation);
    if (indices.size() != type.shape.size() || graph.valueWidth(result) != type.leafWidth())
        return false;
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto index = detail::boundedConstantIndex(graph, indices[axis]);
        if (!index || *index >= static_cast<uint64_t>(type.shape[axis]))
            return false;
    }
    return true;
}

bool cheapScalarStateRead(const Graph& graph, OperationId operation)
{
    if (graph.opKind(operation) != op::registerReadPort) return false;
    const auto results = graph.opResults(operation);
    if (results.size() != 1 || !cheapValue(graph, results.front())) return false;
    const auto state = stateDeclaration(graph, operation);
    if (!state || graph.opKind(state) != op::registerDecl) return false;
    const auto type = dialect::grh::stateLogicalType(graph, state);
    return type.kind == ValueType::Logic && type.domain == LogicDomain::TwoState &&
           type.shape.empty() && type.width > 0 && type.width <= 64 &&
           type.width == graph.valueWidth(results.front());
}

template <typename Substitute>
std::pair<OperationId, ValueId> cloneProducer(Graph& graph, OperationId original, Substitute substitute)
{
    const auto copy = graph.createTemporaryOperation(graph.opKind(original));
    const auto result = graph.opResults(original).front();
    const auto replica = graph.createTemporaryValue(graph.valueLogicalType(result));
    // Grow the copy without retaining views into the graph's shared arenas.
    const auto operandCount = graph.opOperands(original).size();
    for (std::size_t i = 0; i < operandCount; ++i)
        graph.addOperand(copy, substitute(graph.opOperands(original)[i]));
    graph.addResult(copy, replica);
    const auto attributeCount = graph.opAttrRange(original).size();
    for (std::size_t i = 0; i < attributeCount; ++i) {
        const auto attr = graph.opAttrRange(original)[i];
        graph.setAttrView(copy, attr.key(), attr.value());
    }
    graph.copyOpSrcLoc(copy, graph, original);
    graph.copyValueSrcLoc(replica, graph, result);
    return {copy, replica};
}

NodeId ownerOf(const Graph& graph, const std::vector<NodeId>& owners, ValueId value)
{
    return owners[graph.valueDef(value).index];
}

bool canReceive(const Graph& graph, const Node& node)
{
    if (node.kind == NodeKind::Call || node.members.empty() || node.decodeFamily)
        return false;
    return std::ranges::all_of(node.members, [&](OperationId member) {
        const auto kind = graph.opKind(member);
        if (isWrite(kind))
            return !readAttribute<int64_t>(graph, member, simplify::writeGroupAttr);
        const auto effect = operationEffect(graph, member);
        return kind != simplify::fixedPoint && (effect == OpEffect::Pure || effect == OpEffect::ReadState);
    });
}

struct Gain {
    long double work;
    double benefit;
    double cost;
};

struct Proposal {
    const Candidate* candidate;
    bool remove;
    Gain gain;
};

enum class DuplicateStep { DuplicateProducers };

constexpr std::string_view duplicateProducerAction = "duplicateProducer";
constexpr std::string_view duplicateActions[] = {duplicateProducerAction};
constexpr AgendaStep<DuplicateStep> duplicateAgenda[] = {
    {DuplicateStep::DuplicateProducers, duplicateActions, CandidateSelection::All, AgendaStop::AfterScan},
};

Gain estimate(const DuplicateOptions& options, const Candidate& candidate,
              const Schedule& schedule, bool remove)
{
    const auto members = candidate.members;
    const auto net = candidate.destinations.size() - static_cast<std::size_t>(remove);
    double benefit = 0;
    double cost = static_cast<double>(members) * net;
    for (const auto& destination : candidate.destinations) {
        const auto affected = schedule.nodes[destination.node].members.size() + members;
        cost += static_cast<double>(options.wakeCost) * affected * destination.wakes;
        benefit += static_cast<double>(options.boundaryCost) * destination.values;
    }
    if (remove)
        benefit += static_cast<double>(options.fixedCost) +
                   static_cast<double>(options.boundaryCost) * candidate.publishedValues;
    return {static_cast<long double>(members) * net, benefit, cost};
}

double duplicateScore(const Gain& gain)
{
    return gain.benefit > gain.cost ? gain.benefit / std::max(1.0, gain.cost) : 0.0;
}

DuplicateCensus census(const Schedule& schedule)
{
    DuplicateCensus result;
    result.nodes = schedule.nodes.size();
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode)
            continue;
        ++result.publishedValues;
        result.edges += row.consumers.size();
    }
    return result;
}

void writeMembers(std::ostream& output, const Node& node)
{
    bool first = true;
    for (const auto member : node.members) {
        if (!first)
            output << ' ';
        output << member.index;
        first = false;
    }
}

void absorb(Graph& graph, Schedule& schedule, const Candidate& candidate, bool remove,
            std::ostream* decisions)
{
    const auto& source = schedule.nodes[candidate.producer];
    const auto originalNode = remove ? candidate.destinations.front().node : noNode;
    std::vector<std::pair<ValueId, ValueId>> replacements;
    replacements.reserve(source.members.size());
    for (const auto destination : candidate.destinations) {
        auto& node = schedule.nodes[destination.node];
        if (decisions) {
            writeMembers(*decisions, source);
            *decisions << ',' << remove << ',';
            writeMembers(*decisions, node);
            *decisions << ',' << destination.wakes << ','
                       << (destination.node == originalNode ? 0 : source.members.size()) << '\n';
        }
        if (destination.node == originalNode)
            continue;
        replacements.clear();
        const auto substitute = [&](ValueId value) {
            const auto match = std::ranges::find(replacements, value, &std::pair<ValueId, ValueId>::first);
            return match == replacements.end() ? value : match->second;
        };
        for (const auto original : source.members) {
            const auto result = graph.opResults(original).front();
            const auto [copy, replica] = cloneProducer(graph, original, substitute);
            replacements.emplace_back(result, replica);
            schedule.copies.push_back({original, copy, destination.node});
            schedule.cones.operations.emplace(copy, Cone::Compute);
            schedule.units.push_back(copy);
        }
        for (const auto member : node.members) {
            const auto count = graph.opOperands(member).size();
            for (std::size_t i = 0; i < count; ++i) {
                const auto oldValue = graph.opOperands(member)[i];
                const auto newValue = substitute(oldValue);
                if (newValue != oldValue)
                    graph.replaceOperand(member, i, newValue);
            }
        }
        const auto copies = std::span(schedule.copies).last(source.members.size());
        for (const auto& copy : copies)
            node.members.push_back(copy.copy);
    }
    if (remove) {
        auto& members = schedule.nodes[originalNode].members;
        members.insert(members.end(), source.members.begin(), source.members.end());
        schedule.nodes[candidate.producer].members.clear();
    }
}

} // namespace

SplitSharedMetrics splitSharedValues(Graph& graph, Schedule& schedule, std::optional<double> budget,
                                     guide::Model* model, bool keepDeclared)
{
    constexpr std::size_t maxMembers = 4;
    const auto operations = graph.operations();
    SplitSharedMetrics metrics{.graphOperations = operations.size()};
    if (budget) {
        if (!std::isfinite(*budget) || *budget < 0 || *budget > 1)
            throw std::invalid_argument("Stage-two shared value splitting requires a budget in [0, 1]");
        if (!schedule.nodes.empty())
            throw std::invalid_argument("Stage-two shared value splitting requires ungrouped Compute units");
        metrics.budgetOperations = static_cast<std::size_t>(metrics.graphOperations * *budget);
    }
    if (schedule.units.empty())
        return metrics;

    struct Unit {
        std::size_t position = 0;
        std::size_t interval = 0;
        bool reader = false;
        bool producer = false;
        bool splitReader = false;
        bool copied = false;
    };
    const auto maxOp = std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<Unit> units(static_cast<std::size_t>(maxOp) + 1);
    std::size_t interval = 0;
    for (std::size_t i = 0; i < schedule.units.size(); ++i) {
        const auto operation = schedule.units[i];
        const auto kind = graph.opKind(operation);
        const auto effect = operationEffect(graph, operation);
        auto& unit = units[operation.index];
        // P-04 separates combinational components at calls and external effects.
        if (isCall(kind) || effect == OpEffect::External) {
            ++interval;
            continue;
        }
        unit.position = i;
        unit.interval = interval;
        if (isWrite(kind) || kind == dialect::grhsim::op::systemFunction || kind == simplify::fixedPoint ||
            graph.opAttrRange(operation).find(decodeFamilyAttr))
            continue;
        unit.reader = effect == OpEffect::Pure || effect == OpEffect::ReadState;
        unit.producer = effect == OpEffect::Pure && canCloneOperation(graph, operation) &&
                        graph.opResults(operation).size() == 1 &&
                        !(keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation)));
    }
    const auto excludePhase = [&](std::span<const OperationId> members) {
        for (const auto operation : members) {
            units[operation.index].reader = false;
            units[operation.index].producer = false;
        }
    };
    excludePhase(schedule.cones.event);
    excludePhase(schedule.cones.output);
    auto protectedValues = simplify::externalPortValues(graph);
    protectedValues.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
    const auto protectedValue = [&](ValueId value) {
        return graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value) ||
               (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(value))) || protectedValues.contains(value);
    };

    struct PlannedSplit {
        OperationId reader;
        std::array<OperationId, maxMembers> members;
        std::size_t size;
    };
    std::vector<PlannedSplit> splits;
    std::vector<OperationId> cone;
    std::vector<uint32_t> visited(units.size());
    const auto position = [&](OperationId operation) { return units[operation.index].position; };
    for (const auto root : schedule.units) {
        const auto& source = units[root.index];
        if (!source.producer)
            continue;
        const auto result = graph.opResults(root).front();
        const auto uses = graph.valueUsers(result);
        if (uses.size() < 2 || protectedValue(result))
            continue;
        std::array<OperationId, 2> readers{};
        std::size_t readerCount = 0;
        for (const auto& use : uses) {
            if (std::ranges::find(readers, use.operation) != readers.end())
                continue;
            if (readerCount == readers.size() || !units[use.operation.index].reader) {
                readerCount = 0;
                break;
            }
            readers[readerCount++] = use.operation;
        }
        if (readerCount != readers.size())
            continue;

        cone.clear();
        cone.push_back(root);
        bool sameInterval = std::ranges::all_of(readers, [&](OperationId reader) {
            return units[reader.index].interval == source.interval;
        });
        bool conflict = std::ranges::any_of(readers, [&](OperationId reader) {
            return units[reader.index].copied;
        });
        for (std::size_t i = 0; i < cone.size(); ++i) {
            const auto consumer = cone[i];
            const auto& unit = units[consumer.index];
            sameInterval &= unit.interval == source.interval;
            conflict |= unit.splitReader;
            for (const auto operand : graph.opOperands(consumer)) {
                const auto producer = graph.valueDef(operand);
                if (!units[producer.index].producer || visited[producer.index] == root.index ||
                    protectedValue(operand))
                    continue;
                if (std::ranges::all_of(graph.valueUsers(operand), [&](const ValueUser& use) {
                    return use.operation == consumer;
                })) {
                    visited[producer.index] = root.index;
                    cone.push_back(producer);
                }
            }
        }
        const auto members = cone.size();
        const std::size_t bucket = members == 1 ? 0 : members <= maxMembers ? 1 : members <= 16 ? 2 : 3;
        ++metrics.coneSizes[bucket];
        metrics.effectSafeConeSizes[bucket] += sameInterval;
        if (!sameInterval || members > maxMembers || conflict ||
            members > metrics.budgetOperations - metrics.addedOperations)
            continue;

        // Cloning another split's reader would turn its private copy back into a shared value.
        for (const auto reader : readers)
            units[reader.index].splitReader = true;
        for (const auto member : cone)
            units[member.index].copied = true;
        std::ranges::sort(cone, {}, position);
        auto& split = splits.emplace_back();
        split.reader = std::ranges::max(readers, {}, position);
        std::ranges::copy(cone, split.members.begin());
        split.size = members;
        metrics.addedOperations += members;
    }
    metrics.splitValues = splits.size();
    if (!splits.empty()) {
        std::vector<OperationId> replicas(units.size());
        for (const auto& split : splits) {
            const auto members = std::span(split.members).first(split.size);
            std::array<std::pair<ValueId, ValueId>, maxMembers> replacements;
            std::size_t replaced = 0;
            for (const auto member : members) {
                const auto result = graph.opResults(member).front();
                const auto substitute = [&](ValueId value) {
                    const auto current = std::span(replacements).first(replaced);
                    const auto found = std::ranges::find(current, value, &std::pair<ValueId, ValueId>::first);
                    return found == current.end() ? value : found->second;
                };
                const auto [copy, replica] = cloneProducer(graph, member, substitute);
                if (model)
                    guide::inheritClonedRecords(*model, member, copy, result, replica);
                replacements[replaced++] = {result, replica};
                replicas[member.index] = copy;
                schedule.cones.operations.emplace(copy, Cone::Compute);
            }
            const auto [original, replica] = replacements[replaced - 1];
            const auto operandCount = graph.opOperands(split.reader).size();
            for (std::size_t i = 0; i < operandCount; ++i)
                if (graph.opOperands(split.reader)[i] == original)
                    graph.replaceOperand(split.reader, i, replica);
        }

        // Inputs precede each original member. Inserting its clone immediately
        // afterwards keeps both cones topological and in their original interval.
        std::vector<OperationId> expanded;
        expanded.reserve(schedule.units.size() + metrics.addedOperations);
        for (const auto operation : schedule.units) {
            expanded.push_back(operation);
            if (const auto copy = replicas[operation.index])
                expanded.push_back(copy);
        }
        schedule.units = std::move(expanded);
    }
    if (budget)
        StructurePhases{graph}.record("SplitSharedValues", schedule.units);
    return metrics;
}

// Replicate at most one cheap expression per remote cache group. Never
// introduce a new cross-group operand just to remove a result transfer.
std::size_t replicateClusterInputs(Graph& graph, Schedule& schedule, std::size_t threads,
                                   std::size_t budget, bool keepDeclared)
{
    if (!budget || !schedule.mtasks || schedule.cacheGroups == 1) return 0;
    const auto external = simplify::externalPortValues(graph);
    const auto cores = schedule.simThreads / schedule.cacheGroups;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> owner;
    std::vector<std::unordered_set<ValueId, ValueIdHash>> inputs(schedule.cacheGroups);
    for (const auto& task : schedule.mtasks->tasks) {
        const auto home = task.thread / cores;
        for (auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            for (auto member : schedule.nodes[node].members) {
                owner.emplace(member, home);
                for (auto v : graph.opOperands(member)) inputs[home].insert(v);
            }
    }
    std::unordered_set<OperationId, OperationIdHash> reserved;
    for (const auto& copy : schedule.copies) {
        reserved.insert(copy.original);
        reserved.insert(copy.copy);
    }
    for (const auto& family : schedule.decodeFamilies) {
        reserved.insert(graph.valueDef(family.input));
        for (const auto& row : family.rows) reserved.insert(graph.valueDef(row.result));
    }
    const auto before = schedule.copies.size();
    for (const auto& row : schedule.boundaries) {
        if (row.event || row.output || row.nba || row.producer == noNode || external.contains(row.value)) continue;
        const auto op = graph.valueDef(row.value);
        if (!owner.contains(op) || reserved.contains(op) || !cheapOperation(graph, op) ||
            graph.opAttrRange(op).find(decodeFamilyAttr) ||
            !canCloneOperation(graph, op) || (keepDeclared && (graph.isDeclaredSymbol(graph.operationSymbol(op)) ||
            graph.isDeclaredSymbol(graph.valueSymbol(row.value))))) continue;
        std::map<std::size_t, std::vector<ValueUser>> destinations;
        for (const auto& use : graph.valueUsers(row.value))
            if (auto it = owner.find(use.operation); it != owner.end() &&
                !graph.opAttrRange(use.operation).find(decodeFamilyAttr))
                destinations[it->second].push_back(use);
        if (!destinations.erase(owner.at(op))) continue;
        for (const auto& [home, readers] : destinations) {
            if (!std::ranges::all_of(graph.opOperands(op), [&](auto v) {
                    const auto def = graph.valueDef(v);
                    return inputs[home].contains(v) || (def && graph.opKind(def) == dialect::grh::op::constant);
                })) continue;
            const auto [copy, result] = cloneProducer(graph, op, [](ValueId v) { return v; });
            for (const auto& use : readers) graph.replaceOperand(use.operation, use.operandIndex, result);
            schedule.copies.push_back({op, copy, noNode});
            if (!--budget) break;
        }
        if (!budget) break;
    }
    if (schedule.copies.size() != before) {
        schedule.cones = classifyCones(graph, threads, false, {}, true);
        coarsenGraph(graph, schedule, threads);
    }
    return schedule.copies.size() - before;
}

void splitEventWriteData(Graph& graph, Schedule& schedule, double epsilon, std::size_t threads,
                         bool keepDeclared, guide::Model* model)
{
    if (schedule.partitionMode != PartitionMode::EventTwoLayer ||
        !std::isfinite(epsilon) || epsilon < 0 || epsilon > 1)
        throw std::invalid_argument("Event write duplication requires event-two-layer and epsilon in [0, 1]");
    if (epsilon == 0 || !schedule.copies.empty())
        return;
    schedule.epsilon = epsilon;
    if (schedule.units.empty() || !schedule.boundaryCost)
        return;
    const auto* scalarReadSetting = std::getenv("GRHSIM_PARTITION_SCALAR_STATE_READ_LOCALIZATION");
    const bool envHierRepCut = resolveHierGeometry(schedule.simThreads, schedule.cacheGroups).has_value();
    // On single-CCD (1T/8T 1x8) and Hierarchical RepCut (independent 1x8 CCD islands with 0 cross-CCD WAR),
    // localizing scalar state reads into writers cuts active_[] traffic & supernode count ~45%.
    // On flat multi-CCD (cacheGroups > 1 without HierRepCut), keep OFF to avoid cross-CCD WAR chains.
    const bool localizeScalarStateReads = scalarReadSetting
        ? (std::string_view(scalarReadSetting) != "0")
        : (schedule.cacheGroups <= 1 || envHierRepCut);

    struct Reader {
        OperationId operation;
        std::size_t operand;
    };
    struct Split {
        std::vector<OperationId> cone;
        std::vector<Reader> readers;
    };
    std::vector<Split> splits;
    {
        const auto identities = collectDetectorIdentities(graph);
        const auto events = analyzeEvents(graph, schedule.cones, &identities);
        // Preview the actual A2/A3 owners. Readers sharing one destination
        // need only one copy, even when the value occurs at many operands.
        const auto aggregation = collectEffectAggregation(graph, schedule.cones, events, nullptr, {}, false,
                                                          schedule.simThreads, schedule.threadsDpi);
        const auto ownership = formEventNodes(graph, schedule, events, aggregation, {});
        const auto owner = [&](OperationId op) {
            return op ? ownership.ownerByOp[op.index] : kNoCensusNode;
        };
        const auto operations = graph.operations();
        const auto maxIndex = std::ranges::max(operations, {}, &OperationId::index).index;
        std::vector<uint8_t> sharedPhase(static_cast<std::size_t>(maxIndex) + 1);
        for (const auto op : schedule.cones.event)
            sharedPhase[op.index] = true;
        for (const auto op : schedule.cones.output)
            sharedPhase[op.index] = true;
        auto visible = simplify::externalPortValues(graph);
        visible.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
        for (const auto& family : schedule.decodeFamilies) {
            visible.insert(family.input);
            for (const auto& row : family.rows)
                visible.insert(row.result);
        }

        const auto size = [&](OperationId op) {
            if (localizeScalarStateReads && cheapScalarStateRead(graph, op))
                return std::optional<std::size_t>{1};
            auto weight = guide::estimateEmissionSize(graph.opKind(op), guide::emissionSizeWidth(graph, op));
            if (!weight && cheapIndexedStateRead(graph, op))
                weight = 2; // Fixed-offset scalar load and binding.
            return weight;
        };
        std::size_t originalSize = 0;
        for (const auto op : operations)
            originalSize += size(op).value_or(1);
        auto remaining = static_cast<std::size_t>(originalSize * epsilon);
        const auto cloneable = [&](OperationId op) {
            const auto* source = events.find(op);
            if (!source || source->selfEvent != emptyEvent || source->userEvent == emptyEvent ||
                sharedPhase[op.index] || (!cheapOperation(graph, op) && !cheapIndexedStateRead(graph, op) &&
                                           !(localizeScalarStateReads && cheapScalarStateRead(graph, op))) ||
                !canCloneOperation(graph, op) ||
                (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(op))))
                return false;
            const auto result = graph.opResults(op).front();
            return !visible.contains(result) && !graph.valueIsInput(result) && !graph.valueIsOutput(result) &&
                   !graph.valueIsInout(result) && !(keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(result)));
        };
        std::vector<uint32_t> rank(sharedPhase.size());
        for (uint32_t i = 0; i < schedule.units.size(); ++i)
            rank[schedule.units[i].index] = i;
        std::vector<uint8_t> reserved(sharedPhase.size());
        std::vector<OperationId> cone;
        std::vector<ValueId> inputs;
        std::map<uint32_t, std::vector<Reader>> groups;
        std::unordered_set<uint32_t> pinned;
        std::vector<uint32_t> sameGateWrites;
        // Visit two-use loads first to localize them before larger cones.
        std::vector<OperationId> candidates, smallReads, others;
        for (const auto producer : schedule.units | std::views::reverse) {
            const auto results = graph.opResults(producer);
            if (results.size() != 1) continue;
            const auto users = graph.valueUsers(results.front()).size();
            if (users < 2 || !cloneable(producer)) continue;
            // Stable buckets avoid recomputing read eligibility at each comparison.
            const bool read = localizeScalarStateReads ?
                cheapScalarStateRead(graph, producer) || cheapIndexedStateRead(graph, producer) :
                graph.opKind(producer) == op::registerReadArrayPort;
            if (read && users == 2)
                candidates.push_back(producer);
            else if (read && localizeScalarStateReads && users <= 8)
                smallReads.push_back(producer);
            else
                others.push_back(producer);
        }
        candidates.insert(candidates.end(), smallReads.begin(), smallReads.end());
        candidates.insert(candidates.end(), others.begin(), others.end());
        // R-06b. A shared expression such as old + increment can have a hot
        // writer and a cold formatting use. Give the task a private copy of
        // the expression and its exclusive loads. The original then has one
        // consumer and can merge into the writer without publishing the sum.
        // Event analysis below rebuilds both sets of read-before-write edges.
        const auto isolateArgument = [&](OperationId producer) {
            if (!localizeScalarStateReads || !remaining) return false;
            const auto uses = graph.valueUsers(graph.opResults(producer).front());
            if (uses.size() != 2) return false;
            const auto task = std::ranges::find_if(uses, [&](const auto& use) {
                return use.operandIndex >= 2 && graph.opKind(use.operation) == dialect::grhsim::op::systemTask;
            });
            if (task == uses.end() || !cheapOperation(graph, producer)) return false;
            const auto sink = task->operation;
            const auto* effect = events.find(sink);
            if (!effect || effect->selfEvent == emptyEvent || !isEdgeDrivenCall(graph, sink) || isDelayedDisplay(graph, sink) ||
                !graph.opResults(sink).empty() || sharedPhase[sink.index] ||
                events.outsideUserReasons(sink, task->operandIndex) ||
                !events.isComputeUse(sink, task->operandIndex) ||
                events.event(effect->selfEvent).kind != EventKind::Gate ||
                simplify::logicConstant(graph, graph.opOperands(sink)[1])) return false;
            const auto other = (task == uses.begin() ? uses.back() : uses.front()).operation;
            if (!isWrite(graph.opKind(other)) && !cheapOperation(graph, other)) return false;
            cone.clear();
            auto cost = size(producer).value_or(remaining + 1);
            for (const auto arg : graph.opOperands(producer)) {
                const auto def = graph.valueDef(arg);
                if (!def || !cheapScalarStateRead(graph, def)) continue;
                if (reserved[def.index] || graph.valueUsers(arg).size() != 1 || !cloneable(def)) return false;
                cone.push_back(def);
                ++cost;
            }
            if (cone.empty() || cost > remaining) return false;
            cone.push_back(producer);
            splits.push_back({cone, {{sink, task->operandIndex}}});
            remaining -= cost;
            for (const auto member : cone) reserved[member.index] = true;
            return true;
        };
        for (const auto producer : candidates) {
            if (reserved[producer.index])
                continue;
            if (isolateArgument(producer)) continue;
            const bool localRead = localizeScalarStateReads &&
                (cheapScalarStateRead(graph, producer) || cheapIndexedStateRead(graph, producer));
            if (!remaining && !localRead) continue;
            const auto value = graph.opResults(producer).front();
            const auto uses = graph.valueUsers(value);
            const auto source = owner(producer);
            groups.clear();
            pinned.clear();
            sameGateWrites.clear();
            for (const auto& use : uses) {
                const auto op = use.operation;
                const auto* reader = events.find(op);
                if (!reader || reader->userEvent == emptyEvent || !events.isComputeUse(op, use.operandIndex))
                    continue;
                const auto operands = graph.opOperands(op);
                const auto kind = graph.opKind(op);
                const auto data = dialect::grhsim::writerDataOperandIndex(kind, operands.size());
                const bool writeData = data && *data == use.operandIndex && std::ranges::count(operands, value) == 1;
                // Compute uses exclude the fire slot. One copy serves every slot in this destination.
                const bool writerReader = localRead && dialect::grhsim::isWriter(kind);
                const bool pureReader = reader->selfEvent == emptyEvent && operationEffect(graph, op) == OpEffect::Pure &&
                                        kind != simplify::fixedPoint;
                const auto domain = reader->selfEvent == emptyEvent ? reader->userEvent : reader->selfEvent;
                const auto destination = owner(op);
                const auto eventKind = events.event(domain).kind;
                const bool eligibleDomain = eventKind == EventKind::Gate ||
                                            (localRead && pureReader && eventKind == EventKind::Top);
                if ((!writeData && !writerReader && !pureReader) || destination == kNoCensusNode || destination == source ||
                    ownership.decodeFamilyByNode[destination] != kNoCensusNode || sharedPhase[op.index] ||
                    events.outsideUserReasons(op, use.operandIndex) || !eligibleDomain) {
                    pinned.insert(destination);
                    continue;
                }
                if ((writeData || writerReader) &&
                    eventContains(events.event(domain), events.event(events.find(producer)->userEvent)))
                    sameGateWrites.push_back(destination);
                groups[destination].push_back({op, use.operandIndex});
            }
            for (const auto destination : pinned)
                groups.erase(destination);
            if (groups.empty() || pinned.size() > 1 || (pinned.empty() && groups.size() == 1))
                continue;

            // Copy the complete private expression. Exposing a previously
            // private input would merely exchange one publication for another.
            cone.assign(1, producer);
            inputs.clear();
            std::size_t cost = 0;
            bool feasible = true;
            bool stateRead = false;
            for (std::size_t i = 0; feasible && i < cone.size(); ++i) {
                const auto member = cone[i];
                const auto weight = size(member);
                if (!weight || (!localRead && *weight > remaining - cost) ||
                    !cloneable(member) || reserved[member.index]) {
                    feasible = false;
                    break;
                }
                cost += *weight;
                if (static_cast<long double>(schedule.wakeCost) * cost >= schedule.boundaryCost) {
                    feasible = false;
                    break;
                }
                // cloneable proved every axis constant, including equal-width
                // assign views. The emitted load uses only the fixed offset.
                if (graph.opKind(member) == op::registerReadArrayPort ||
                    graph.opKind(member) == op::registerReadPort) {
                    stateRead = true;
                    continue;
                }
                for (const auto input : graph.opOperands(member)) {
                    const auto def = graph.valueDef(input);
                    if (owner(def) == kNoCensusNode || graph.opKind(def) == op::constant)
                        continue;
                    if (localizeScalarStateReads && def != producer && cheapScalarStateRead(graph, def)) {
                        feasible = false;
                        break;
                    }
                    if (owner(def) == source) {
                        if (std::ranges::find(cone, def) == cone.end())
                            cone.push_back(def);
                    } else if (std::ranges::find(inputs, input) == inputs.end()) {
                        inputs.push_back(input);
                    }
                }
            }
            if (!feasible)
                continue;
            // A private fixed-offset load can also remove a publication
            // between two distinct semantic nodes on the very same edge.
            if (!stateRead)
                pinned.insert(sameGateWrites.begin(), sameGateWrites.end());
            std::ranges::sort(cone, {}, [&](OperationId op) { return rank[op.index]; });
            // One destination removes at most one notification. Require all
            // external inputs to be available there already. Leave an original
            // reader in place even if every domain is eligible.
            for (const auto& [destination, readers] : groups) {
                const bool addsInput = std::ranges::any_of(inputs, [&](ValueId input) {
                    return owner(graph.valueDef(input)) != destination &&
                           std::ranges::none_of(graph.valueUsers(input), [&](const auto& use) {
                               return owner(use.operation) == destination && events.isComputeUse(use.operation, use.operandIndex);
                           });
                });
                if (addsInput)
                    pinned.insert(destination);
            }
            if (pinned.size() > 1)
                continue;
            // Price the entire split before consuming budget. Partial splits
            // leave a shared root published and pay for extra producer work.
            if (pinned.empty()) {
                const auto original = std::ranges::min_element(groups, {}, [](const auto& group) {
                    return std::ranges::min_element(group.second, {}, [](Reader r) { return r.operation.index; })
                        ->operation.index;
                });
                groups.erase(original);
            } else {
                groups.erase(*pinned.begin());
            }
            // Each fixed load replaces a storage load and removes the shared publication.
            const bool freeRead = localRead && stateRead && cone.size() == 1 && groups.size() <= 7;
            if (groups.empty() || (!freeRead && cost > remaining / groups.size()))
                continue;
            for (const auto& [destination, readers] : groups) {
                splits.push_back({cone, readers});
                if (!freeRead) remaining -= cost;
            }
            for (const auto member : cone)
                reserved[member.index] = true;
            for (const auto input : inputs)
                reserved[graph.valueDef(input).index] = true;
        }

        // Phase-4 Track 2B (2D Double Partitioning Outer Vertical Layer):
        // Strictly multi-CCD without Hierarchical RepCut (which runs its own full C-CCD outer RepCut).
        // 8T (1x8) is 100% untouched.
        if (schedule.cacheGroups > 1 && !envHierRepCut) {
            const auto outerCloneable = [&](OperationId op) {
                const auto* source = events.find(op);
                if (!source || source->selfEvent != emptyEvent || source->userEvent == emptyEvent ||
                    sharedPhase[op.index] ||
                    (!cheapOperation(graph, op) && !cheapScalarStateRead(graph, op)) ||
                    !canCloneOperation(graph, op) ||
                    (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(op))))
                    return false;
                const auto results = graph.opResults(op);
                if (results.size() != 1) return false;
                const auto result = results.front();
                return !visible.contains(result) && !graph.valueIsInput(result) && !graph.valueIsOutput(result) &&
                       !graph.valueIsInout(result) && !(keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(result)));
            };
            std::vector<uint8_t> outerReserved = reserved;
            for (const auto& sp : splits)
                for (const auto& r : sp.readers)
                    if (r.operation.index < outerReserved.size())
                        outerReserved[r.operation.index] = 1;
            std::vector<OuterRepCutSplit> outerSplits;
            runOuterCcdRepCutAndFreeRead(
                graph, schedule, events, ownership, sharedPhase, rank, outerReserved, model, keepDeclared,
                [](const Graph& g, OperationId op) { return cheapOperation(g, op); },
                [](const Graph& g, OperationId op) { return cheapScalarStateRead(g, op); },
                outerCloneable, outerSplits);
            for (auto& os : outerSplits) {
                Split sp;
                sp.cone = std::move(os.cone);
                sp.readers.reserve(os.readers.size());
                for (const auto& r : os.readers)
                    sp.readers.push_back({r.operation, r.operand});
                splits.push_back(std::move(sp));
            }
        }
    }
    if (splits.empty())
        return;
    std::unordered_map<ValueId, ValueId, ValueIdHash> replacements;
    for (const auto& split : splits) {
        replacements.clear();
        for (const auto member : split.cone) {
            const auto [copy, replica] = cloneProducer(graph, member, [&](ValueId input) {
                const auto it = replacements.find(input);
                return it == replacements.end() ? input : it->second;
            });
            const auto originalResult = graph.opResults(member).front();
            replacements.emplace(originalResult, replica);
            schedule.copies.push_back({member, copy, noNode});
            if (model && model->supportsCloneInheritance())
                guide::inheritClonedRecords(*model, member, copy, originalResult, replica);
        }
        const auto root = replacements.at(graph.opResults(split.cone.back()).front());
        for (const auto& reader : split.readers) {
            const auto origVal = graph.opOperands(reader.operation)[reader.operand];
            const auto it = replacements.find(origVal);
            graph.replaceOperand(reader.operation, reader.operand,
                                 it != replacements.end() ? it->second : root);
        }
    }
    if (model)
        guide::invalidateEventNeeds(*model);
    schedule.cones = classifyCones(graph, threads, false, {}, true);
    coarsenGraph(graph, schedule, threads);
}

void duplicateGraph(Graph& graph, Schedule& schedule, const DuplicateOptions& options,
                    std::size_t threads, std::ostream* decisions, const guide::Model& model, bool keepDeclared)
{
    if (!std::isfinite(options.epsilon) || options.epsilon < 0 || options.epsilon > 1 ||
        !options.maxMembers)
        throw std::invalid_argument("Stage-two duplication requires epsilon in [0, 1] and positive max-members");
    if (!schedule.compute.empty() || !schedule.copies.empty() || schedule.duplicateMetrics)
        throw std::invalid_argument("Stage-two duplication requires a fresh, unordered partition");
    const bool fixedMembership = schedule.partitionMode == PartitionMode::Pack ||
                                 schedule.partitionMode == PartitionMode::Semantic;
    schedule.epsilon = fixedMembership ? 0.0 : options.epsilon;
    if (decisions)
        *decisions << "producer_members,removed,destination_members,new_wake_sources,copied_members\n";
    // The default path preserves the previous partition and checkpoint format.
    if (!schedule.epsilon && !decisions) {
        StructurePhases{graph}.record("DuplicateProducers", schedule);
        return;
    }

    {
        Schedule boundaries;
        boundaries.nodes.swap(schedule.nodes);
        boundaries.cones.event = schedule.cones.event;
        boundaries.cones.output = schedule.cones.output;
        buildBoundaries(graph, boundaries, threads);
        schedule.duplicateMetrics.emplace().before = census(boundaries);
        schedule.nodes.swap(boundaries.nodes);
        if (!schedule.epsilon) {
            schedule.duplicateMetrics->after = schedule.duplicateMetrics->before;
            StructurePhases{graph}.record("DuplicateProducers", schedule);
            return;
        }
    }

    auto& metrics = *schedule.duplicateMetrics;
    const auto capacity = schedule.capacityLimit();
    const auto operations = graph.operations();
    const long double budget = static_cast<long double>(schedule.epsilon) * operations.size();
    const auto maxIndex = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<NodeId> owners(static_cast<std::size_t>(maxIndex) + 1, noNode);
    const auto nodeCount = schedule.nodes.size();
    for (NodeId node = 0; node < nodeCount; ++node)
        for (const auto member : schedule.nodes[node].members)
            owners[member.index] = node;
    const auto values = graph.values();
    const auto maxValue = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
    std::vector<uint8_t> visible(static_cast<std::size_t>(maxValue) + 1);
    for (const auto value : schedule.cones.visible)
        visible[value.index] = 1;
    for (const auto value : simplify::externalPortValues(graph))
        visible[value.index] = 1;

    std::vector<uint8_t> receivers(nodeCount);
    simplify::parallelFor(nodeCount, threads, [&](NodeId node) {
        receivers[node] = canReceive(graph, schedule.nodes[node]);
    });
    std::vector<Candidate> candidates(nodeCount);
    simplify::parallelFor(nodeCount, threads, [&](NodeId producer) {
        const auto& source = schedule.nodes[producer];
        const auto size = source.members.size();
        if (source.kind != NodeKind::Combinational || !source.gate.empty() || source.decodeFamily ||
            !size || size > options.maxMembers || size >= capacity ||
            !std::ranges::all_of(source.members, [&](OperationId member) {
                if (!cheapOperation(graph, member)) return false;
                const auto result = graph.opResults(member).front();
                return !graph.valueIsInput(result) && !graph.valueIsOutput(result) && !graph.valueIsInout(result) &&
                       !(keepDeclared && (graph.isDeclaredSymbol(graph.operationSymbol(member)) ||
                                          graph.isDeclaredSymbol(graph.valueSymbol(result))));
            }))
            return;
        auto& candidate = candidates[producer];
        candidate.producer = producer;
        candidate.members = size;
        WakeSources incoming{};
        std::vector<std::pair<NodeId, uint32_t>> users;
        for (const auto member : source.members) {
            for (const auto value : graph.opOperands(member))
                if (ownerOf(graph, owners, value) != producer)
                    addSource(incoming, value.index, false);
            const auto value = graph.opResults(member).front();
            candidate.phaseVisible |= visible[value.index];
            bool published = false;
            for (const auto use : graph.valueUsers(value)) {
                const auto user = owners[use.operation.index];
                if (user == noNode)
                    candidate.phaseVisible = true;
                else if (user != producer) {
                    users.emplace_back(user, value.index);
                    published = true;
                }
            }
            candidate.publishedValues += published;
        }
        // A phase may also evaluate a Compute member directly. Keep those
        // values and their operands in the original phase schedule.
        if (candidate.phaseVisible)
            return;
        std::ranges::sort(users);
        users.erase(std::unique(users.begin(), users.end()), users.end());
        for (std::size_t begin = 0; begin < users.size();) {
            const auto node = users[begin].first;
            auto end = begin + 1;
            while (end < users.size() && users[end].first == node)
                ++end;
            ++candidate.users;
            const auto& destination = schedule.nodes[node];
            if (receivers[node] && destination.members.size() <= capacity - size) {
                // Compare newly exposed inputs with independently existing
                // wakes. P's output itself is about to become local.
                WakeSources existing{};
                bool backEdge = false;
                for (const auto member : destination.members) {
                    if (isRead(graph.opKind(member)))
                        addSource(existing, stateDeclaration(graph, member).index, true);
                    for (const auto value : graph.opOperands(member)) {
                        const auto owner = ownerOf(graph, owners, value);
                        if (owner != node && owner != producer)
                            addSource(existing, value.index, false);
                    }
                }
                for (const auto member : source.members)
                    for (const auto value : graph.opOperands(member))
                        backEdge |= ownerOf(graph, owners, value) == node;
                if (!backEdge) {
                    const auto broad = std::ranges::any_of(existing, [](uint64_t lane) {
                        return std::popcount(lane) > 56;
                    });
                    const auto wakes = incoming == WakeSources{} ? 0 :
                        broad ? 256 : sourceWeight(incoming, existing);
                    candidate.destinations.push_back({node, wakes, end - begin});
                }
            }
            begin = end;
        }
        const bool remove = !candidate.phaseVisible && candidate.users == candidate.destinations.size();
        if (!remove) {
            std::erase_if(candidate.destinations, [&](const Destination& destination) {
                const auto affected = schedule.nodes[destination.node].members.size() + size;
                return static_cast<double>(options.boundaryCost) * destination.values <=
                       size + static_cast<double>(options.wakeCost) * affected * destination.wakes;
            });
        }
        const auto gain = estimate(options, candidate, schedule, remove && !candidate.destinations.empty());
        if (!candidate.destinations.empty())
            candidate.score = duplicateScore(gain);
    });

    metrics.scratchBytes = owners.capacity() * sizeof(NodeId) + visible.capacity() +
                           receivers.capacity() + candidates.capacity() * sizeof(Candidate);
    for (const auto& candidate : candidates)
        metrics.scratchBytes += candidate.destinations.capacity() * sizeof(Destination);
    std::erase_if(candidates, [](const Candidate& candidate) { return candidate.score == 0; });
    std::ranges::sort(candidates, [](const Candidate& a, const Candidate& b) {
        return a.score == b.score ? a.producer < b.producer : a.score > b.score;
    });

    // Each node participates in at most one accepted change. This keeps the
    // scored operands and capacity valid and avoids copying a copy.
    std::vector<uint8_t> touched(nodeCount);
    long double used = 0;
    const ActionContext context{schedule, model};
    const Action duplicateProducer{
        duplicateProducerAction,
        [&](const ActionContext&, const Proposal& proposal) {
            // Structural legality was checked during candidate construction.
            // Enumeration removes conflicts before recomputing the proposal.
            return !(used + proposal.gain.work > budget);
        },
        [](const ActionContext&, const Proposal& proposal) {
            return duplicateScore(proposal.gain);
        },
        [&](const Proposal& proposal) {
            const auto& candidate = *proposal.candidate;
            const bool remove = proposal.remove;
            absorb(graph, schedule, candidate, remove, decisions);
            used += proposal.gain.work;
            metrics.removedNodes += remove;
            metrics.absorbedConsumers += candidate.destinations.size();
            touched[candidate.producer] = 1;
            for (const auto& destination : candidate.destinations)
                touched[destination.node] = 1;
        },
    };
    runAgenda(std::span<const AgendaStep<DuplicateStep>>{duplicateAgenda}, [&](const auto& step) {
        runCandidates<Proposal>(step, context, duplicateProducer, [&](auto consider) {
            // Keep the initial rank even if a previous application makes
            // some destinations unavailable. Only recheck the current gain.
            for (auto& candidate : candidates) {
                if (touched[candidate.producer])
                    continue;
                std::erase_if(candidate.destinations, [&](const Destination& destination) {
                    return touched[destination.node];
                });
                if (candidate.destinations.empty())
                    continue;
                const bool remove = !candidate.phaseVisible && candidate.destinations.size() == candidate.users;
                consider({&candidate, remove, estimate(options, candidate, schedule, remove)});
            }
        });
    });
    metrics.addedOperations = schedule.copies.size();
    buildBoundaries(graph, schedule, threads);
    metrics.after = census(schedule);
    metrics.after.nodes -= metrics.removedNodes;
    schedule.boundaries.clear();
    StructurePhases{graph}.record("DuplicateProducers", schedule);
}

} // namespace wolvrix::lib::transform::partition
