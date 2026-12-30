#include "core/generation_options.hpp"
#include "effect-census.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include "slang/text/Json.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace sim = dialect::grhsim;

constexpr std::array<std::string_view, 3> groupNames{"same_guard", "same_state", "calls"};
constexpr std::size_t defaultMaxGuardGroupStates = 32;
using EffectIndex = uint32_t;
using Group = std::vector<EffectIndex>;
using Groups = std::vector<Group>;

std::size_t maxGuardGroupStates()
{
    const auto* setting = core::generationOption("partition-max-guard-group-states");
    if (!setting || !*setting) return defaultMaxGuardGroupStates;
    const std::string_view text(setting);
    if (text == "0") return std::numeric_limits<std::size_t>::max();
    std::size_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value > 0
        ? value : defaultMaxGuardGroupStates;
}

struct Effect {
    OperationId operation;
    OperationId state;
    EventId event;
    ValueId guard;
    int64_t writerOrder;
};

struct OrderEdge {
    EffectIndex from;
    EffectIndex to;
    bool call;
};

void field(slang::JsonWriter& writer, std::string_view key, std::string_view value)
{
    writer.writeProperty(key);
    writer.writeValue(value);
}

void field(slang::JsonWriter& writer, std::string_view key, std::size_t value)
{
    writer.writeProperty(key);
    writer.writeValue(static_cast<uint64_t>(value));
}

std::span<const ValueId> writeOperands(const Graph& graph, OperationId operation)
{
    const auto operands = graph.opOperands(operation);
    return graph.opKind(operation) == sim::op::latchWritePort ? operands : operands.subspan(1);
}

class DisjointSets {
public:
    explicit DisjointSets(std::size_t size) : parents_(size), ranks_(size)
    {
        std::iota(parents_.begin(), parents_.end(), 0u);
    }

    uint32_t find(uint32_t member)
    {
        while (parents_[member] != member) {
            parents_[member] = parents_[parents_[member]];
            member = parents_[member];
        }
        return member;
    }

    uint32_t join(uint32_t first, uint32_t second)
    {
        first = find(first);
        second = find(second);
        if (first == second)
            return first;
        if (ranks_[first] < ranks_[second])
            std::swap(first, second);
        parents_[second] = first;
        if (ranks_[first] == ranks_[second])
            ++ranks_[first];
        return first;
    }

private:
    std::vector<uint32_t> parents_;
    std::vector<uint8_t> ranks_;
};

struct GroupAttempts {
    std::size_t accepted = 0;
    std::size_t rejected = 0;
    std::size_t incompatible = 0;
    std::size_t excludedRoots = 0;
    std::size_t alreadyTogether = 0;
};

struct Rejection {
    EffectGroup kind;
    Group members;
    std::vector<OrderEdge> path;
};

class OrderedGrouping {
public:
    OrderedGrouping(const std::vector<Effect>& effects, bool recordMergeRules)
        : sets_(effects.size()), outgoing_(effects.size()),
          memberStamp_(effects.size()), visitStamp_(effects.size()), path_(effects.size()),
          mergeRules_(recordMergeRules ? effects.size() : 0)
    {
    }

    void addEdge(OrderEdge edge) { outgoing_[edge.from].push_back(edge); }
    EffectIndex owner(EffectIndex effect) { return sets_.find(effect); }
    std::uint8_t mergeRules(EffectIndex root) const { return mergeRules_.empty() ? 0 : mergeRules_[root]; }

    void attempt(const Group& group, EffectGroup kind, GroupAttempts& counts)
    {
        if (group.size() < 2)
            return;
        members_.clear();
        for (const auto member : group)
            members_.push_back(owner(member));
        std::ranges::sort(members_);
        members_.erase(std::ranges::unique(members_).begin(), members_.end());
        if (members_.size() < 2) {
            ++counts.alreadyTogether;
            return;
        }
        if (contractionCycle()) {
            ++counts.rejected;
            if (!rejection_) {
                Rejection example{kind, group, {closingEdge_}};
                auto source = owner(closingEdge_.from);
                while (memberStamp_[source] != stamp_) {
                    example.path.push_back(path_[source]);
                    source = owner(path_[source].from);
                }
                std::ranges::reverse(example.path);
                rejection_ = std::move(example);
            }
            return;
        }
        auto merged = members_.front();
        for (const auto member : std::span(members_).subspan(1)) {
            const auto root = sets_.join(merged, member);
            const auto child = root == merged ? member : merged;
            if (!mergeRules_.empty())
                mergeRules_[root] |= mergeRules_[child] | effectGroupBit(kind);
            auto& edges = outgoing_[root];
            auto& others = outgoing_[child];
            edges.insert(edges.end(), others.begin(), others.end());
            others.clear();
            merged = root;
        }
        ++counts.accepted;
    }

    const std::optional<Rejection>& rejection() const { return rejection_; }

private:
    bool contractionCycle()
    {
        // A contraction closes a cycle exactly when a path between two members
        // goes through another node. Edges entirely inside the group disappear.
        ++stamp_;
        for (const auto member : members_)
            memberStamp_[member] = stamp_;
        pending_.clear();
        const auto visit = [&](OrderEdge edge) {
            const auto next = owner(edge.to);
            if (memberStamp_[next] != stamp_ && visitStamp_[next] != stamp_) {
                visitStamp_[next] = stamp_;
                path_[next] = edge;
                pending_.push_back(next);
            }
        };
        for (const auto member : members_)
            for (const auto edge : outgoing_[member])
                visit(edge);
        for (std::size_t i = 0; i < pending_.size(); ++i) {
            for (const auto edge : outgoing_[pending_[i]]) {
                if (memberStamp_[owner(edge.to)] == stamp_) {
                    closingEdge_ = edge;
                    return true;
                }
                visit(edge);
            }
        }
        return false;
    }

    DisjointSets sets_;
    std::vector<std::vector<OrderEdge>> outgoing_;
    std::vector<uint32_t> memberStamp_, visitStamp_;
    std::vector<OrderEdge> path_;
    std::vector<std::uint8_t> mergeRules_;
    Group members_, pending_;
    uint32_t stamp_ = 0;
    OrderEdge closingEdge_{};
    std::optional<Rejection> rejection_;
};

template <typename Key>
Groups collectGroups(Group indices, Key key)
{
    std::ranges::sort(indices, {}, [&](EffectIndex effect) { return std::pair{key(effect), effect}; });
    Groups groups;
    for (const auto effect : indices) {
        if (groups.empty() || key(groups.back().front()) != key(effect))
            groups.emplace_back();
        groups.back().push_back(effect);
    }
    return groups;
}

std::size_t groupSizeBucket(std::size_t size)
{
    if (size > 64)
        return 4;
    if (size > 16)
        return 3;
    if (size > 4)
        return 2;
    if (size > 1)
        return 1;
    return 0;
}

void writeSizes(slang::JsonWriter& writer, const Groups& groups)
{
    constexpr std::array<std::string_view, 5> names{"1", "2-4", "5-16", "17-64", ">64"};
    std::array<std::size_t, names.size()> counts{};
    for (const auto& group : groups)
        ++counts[groupSizeBucket(group.size())];
    writer.writeProperty("size_distribution");
    writer.startObject();
    for (std::size_t i = 0; i < names.size(); ++i)
        field(writer, names[i], counts[i]);
    writer.endObject();
}

void writeGroupSamples(slang::JsonWriter& writer, const Graph& graph, const std::vector<Effect>& effects,
                       const Group& group, const std::vector<EffectIndex>& operationOrder)
{
    constexpr std::size_t sampleLimit = 8;
    const auto samples = std::min(operationOrder.size(), sampleLimit);
    writer.startArray();
    for (std::size_t i = 0; i < samples; ++i) {
        const auto index = operationOrder[i * operationOrder.size() / samples];
        const auto& member = effects[group[index]];
        writer.startObject();
        writer.writeProperty("effect");
        writeCensusOperation(writer, graph, member.operation);
        if (member.state) {
            writer.writeProperty("state");
            writeCensusOperation(writer, graph, member.state);
            field(writer, "writer_order", static_cast<std::size_t>(member.writerOrder));
        }
        writer.endObject();
    }
    writer.endArray();
}

std::size_t countGroupStates(const std::vector<Effect>& effects, const Group& group,
                             std::vector<EffectIndex>* sampleOrder = nullptr)
{
    if (group.size() == 1) {
        if (sampleOrder)
            sampleOrder->push_back(0);
        return 1;
    }
    std::unordered_set<OperationId, OperationIdHash> distinct;
    for (EffectIndex i = 0; i < group.size(); ++i) {
        if (distinct.insert(effects[group[i]].state).second && sampleOrder)
            sampleOrder->push_back(i);
    }
    return distinct.size();
}

void writeGuardGroups(slang::JsonWriter& writer, const Graph& graph, const std::vector<Effect>& effects,
                      const EventAnalysis& analysis, const Groups& groups)
{
    writer.writeProperty("same_guard");
    writer.startObject();
    field(writer, "groups", groups.size());
    writeSizes(writer, groups);
    std::vector<std::size_t> ranked(groups.size());
    std::iota(ranked.begin(), ranked.end(), std::size_t{0});
    const auto count = std::min<std::size_t>(5, ranked.size());
    std::partial_sort(ranked.begin(), ranked.begin() + count, ranked.end(), [&](std::size_t left, std::size_t right) {
        return groups[left].size() != groups[right].size() ?
            groups[left].size() > groups[right].size() : left < right;
    });
    ranked.resize(count);
    std::map<std::size_t, std::size_t> statesPerGroup;
    for (const auto& group : groups)
        ++statesPerGroup[countGroupStates(effects, group)];
    writer.writeProperty("state_count_distribution");
    writer.startObject();
    for (const auto& [states, groupsWithCount] : statesPerGroup)
        field(writer, std::to_string(states), groupsWithCount);
    writer.endObject();
    writer.writeProperty("largest_groups");
    writer.startArray();
    std::vector<EffectIndex> sampleOrder;
    for (const auto index : ranked) {
        const auto& group = groups[index];
        const auto& first = effects[group.front()];
        writer.startObject();
        field(writer, "ports", group.size());
        sampleOrder.clear();
        field(writer, "states", countGroupStates(effects, group, &sampleOrder));
        field(writer, "guard", graph.valueDisplayName(first.guard));
        if (const auto producer = graph.valueDef(first.guard)) {
            writer.writeProperty("guard_producer");
            writeCensusOperation(writer, graph, producer);
        }
        const auto& event = analysis.event(first.event);
        field(writer, "event_kind", event.kind == EventKind::Top ? "top" : "gate");
        writer.writeProperty("event_detectors");
        writer.startArray();
        for (const auto detector : event.detectors)
            writeCensusOperation(writer, graph, detector);
        writer.endArray();
        writer.writeProperty("samples");
        writeGroupSamples(writer, graph, effects, group, sampleOrder);
        writer.endObject();
    }
    writer.endArray();
    writer.endObject();
}

void writeRejections(slang::JsonWriter& writer, const Graph& graph, const std::vector<Effect>& effects,
                     const std::array<GroupAttempts, 3>& attempts, const std::optional<Rejection>& example)
{
    writer.writeProperty("rejected");
    writer.startObject();
    std::size_t total = 0;
    for (const auto& attempt : attempts)
        total += attempt.rejected;
    field(writer, "count", total);
    for (std::size_t i = 0; i < attempts.size(); ++i)
        field(writer, groupNames[i], attempts[i].rejected);
    if (example) {
        writer.writeProperty("example");
        writer.startObject();
        field(writer, "kind", groupNames[static_cast<std::size_t>(example->kind)]);
        field(writer, "members", example->members.size());
        std::vector<EffectIndex> sampleOrder(std::min<std::size_t>(example->members.size(), 8));
        std::iota(sampleOrder.begin(), sampleOrder.end(), 0u);
        writer.writeProperty("candidate_samples");
        writeGroupSamples(writer, graph, effects, example->members, sampleOrder);
        writer.writeProperty("order_path");
        writer.startArray();
        for (const auto edge : example->path) {
            writer.startObject();
            field(writer, "kind", edge.call ? "effect_order" : "writer_order");
            writer.writeProperty("from");
            writeCensusOperation(writer, graph, effects[edge.from].operation);
            writer.writeProperty("to");
            writeCensusOperation(writer, graph, effects[edge.to].operation);
            writer.endObject();
        }
        writer.endArray();
        writer.endObject();
    }
    writer.endObject();

    writer.writeProperty("group_attempts");
    writer.startObject();
    for (std::size_t i = 0; i < attempts.size(); ++i) {
        writer.writeProperty(groupNames[i]);
        writer.startObject();
        field(writer, "accepted", attempts[i].accepted);
        field(writer, "already_together", attempts[i].alreadyTogether);
        field(writer, "incompatible", attempts[i].incompatible);
        field(writer, "excluded_roots", attempts[i].excludedRoots);
        writer.endObject();
    }
    writer.endObject();
}

void absorbPrivateCones(slang::JsonWriter* writer, const Graph& graph, const Cones& cones,
                        const EventAnalysis& analysis, EffectAggregation& result)
{
    auto privateOwner = result.ownerByOp;
    std::vector<std::vector<uint32_t>> writtenStates(result.nodes.size());
    for (uint32_t id = 0; id < result.nodes.size(); ++id) {
        auto& states = writtenStates[id];
        for (const auto operation : result.nodes[id].effects) {
            if (isWrite(graph.opKind(operation)))
                states.push_back(stateDeclaration(graph, operation).index);
            else
                privateOwner[operation.index] = kNoCensusNode;
        }
        std::ranges::sort(states);
        states.erase(std::ranges::unique(states).begin(), states.end());
    }

    auto visible = simplify::externalPortValues(graph);
    visible.insert(cones.visible.begin(), cones.visible.end());
    std::vector<uint8_t> decodeMember(privateOwner.size());
    for (const auto& family : readDecodeFamilies(graph))
        for (const auto& row : family.rows)
            decodeMember[row.operation.index] = true;

    const auto topo = analysis.operationOrder();
    const auto live = [&](OperationId operation) {
        const auto* events = analysis.find(operation);
        return events && analysis.event(events->userEvent).kind != EventKind::Empty;
    };
    for (const auto operation : std::ranges::reverse_view(topo)) {
        if (result.ownerByOp[operation.index] != kNoCensusNode || !live(operation) ||
            decodeMember[operation.index] || graph.opKind(operation) == simplify::fixedPoint)
            continue;
        const auto effect = operationEffect(graph, operation);
        if (effect != OpEffect::Pure && effect != OpEffect::ReadState)
            continue;
        uint32_t owner = kNoCensusNode;
        bool shared = false;
        for (const auto value : graph.opResults(operation)) {
            if (visible.contains(value) ||
                (!cones.outputPhaseLocal && (graph.valueIsOutput(value) || graph.valueIsInout(value)))) {
                shared = true;
                break;
            }
            for (const auto& use : graph.valueUsers(value)) {
                if (!analysis.isComputeUse(use.operation, use.operandIndex) || !live(use.operation))
                    continue;
                const auto user = privateOwner[use.operation.index];
                if (user == kNoCensusNode || (owner != kNoCensusNode && owner != user)) {
                    shared = true;
                    break;
                }
                owner = user;
            }
            if (shared)
                break;
        }
        if (!shared)
            privateOwner[operation.index] = owner;
    }

    // Operand cones that overlap must make one decision. A retained cone may
    // not receive a value from an absorbed cone because the effect must be a sink.
    DisjointSets components(privateOwner.size());
    const auto privateCompute = [&](OperationId operation) {
        return privateOwner[operation.index] != kNoCensusNode &&
               result.ownerByOp[operation.index] == kNoCensusNode;
    };
    for (const auto operation : topo) {
        if (!privateCompute(operation))
            continue;
        const auto owner = privateOwner[operation.index];
        for (const auto value : graph.opOperands(operation)) {
            const auto producer = graph.valueDef(value);
            if (producer && privateCompute(producer) && privateOwner[producer.index] == owner)
                components.join(operation.index, producer.index);
        }
    }

    std::vector<uint8_t> externalState(privateOwner.size());
    std::size_t retainedComponents = 0;
    for (const auto operation : topo) {
        if (!privateCompute(operation) || !isRead(graph.opKind(operation)))
            continue;
        const auto state = stateDeclaration(graph, operation);
        const auto owner = privateOwner[operation.index];
        if (!state || !std::ranges::binary_search(writtenStates[owner], state.index)) {
            auto& external = externalState[components.find(operation.index)];
            retainedComponents += !external;
            external = true;
        }
    }

    std::size_t retainedCones = 0;
    std::size_t retainedOperations = 0;
    std::size_t absorbedOperations = 0;
    std::unordered_set<ValueId, ValueIdHash> retainedRoots;
    for (uint32_t id = 0; writer && id < result.nodes.size(); ++id) {
        for (const auto effect : result.nodes[id].effects) {
            if (!isWrite(graph.opKind(effect)))
                continue;
            for (const auto value : writeOperands(graph, effect)) {
                const auto producer = graph.valueDef(value);
                if (producer && privateCompute(producer) && privateOwner[producer.index] == id &&
                    externalState[components.find(producer.index)])
                    retainedRoots.insert(value);
            }
        }
        retainedCones += retainedRoots.size();
        retainedRoots.clear();
    }
    for (const auto operation : topo) {
        if (!privateCompute(operation))
            continue;
        if (externalState[components.find(operation.index)]) {
            ++retainedOperations;
        } else {
            const auto owner = privateOwner[operation.index];
            result.ownerByOp[operation.index] = owner;
            result.nodes[owner].absorbed.push_back(operation);
            ++absorbedOperations;
        }
    }
    result.absorbedOperations = absorbedOperations;
    if (writer) {
        writer->writeProperty("private_cones");
        writer->startObject();
        field(*writer, "absorbed_operations", absorbedOperations);
        field(*writer, "retained_cones", retainedCones);
        field(*writer, "retained_operations", retainedOperations);
        field(*writer, "retained_overlap_components", retainedComponents);
        writer->endObject();
    }
}
} // namespace

bool relaxEffectOrder(const Graph& graph, OperationId op, ThreadsDpi threadsDpi) {
    const auto kind = graph.opKind(op);
    if (kind == sim::op::systemTask)
        return graph.opResults(op).empty() && !isDelayedDisplay(graph, op);
    if (kind != sim::op::dpicCall)
        return false;
    if (threadsDpi == ThreadsDpi::All || readAttribute<bool>(graph, op, "grhsim.stateless").value_or(false))
        return true;
    const auto symbol = readAttribute<std::string>(graph, op, "targetImportSymbol");
    if (!symbol)
        return false;
    const auto target = graph.findOperation(*symbol);
    return target && graph.opKind(target) == dialect::grh::op::dpicImport &&
           readAttribute<bool>(graph, target, "grhsim.stateless").value_or(false);
}

EffectAggregation collectEffectAggregation(const Graph& graph, const Cones& cones,
                                           const EventAnalysis& analysis, slang::JsonWriter* writer,
                                           std::span<const OperationId> nba, bool recordMergeRules,
                                           std::size_t simThreads, ThreadsDpi threadsDpi, const StateCut* cut)
{
    const auto operations = graph.operations();
    const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    EffectAggregation result;
    result.ownerByOp.resize(static_cast<std::size_t>(maxIndex) + 1, kNoCensusNode);
    const slang::flat_hash_set<OperationId, OperationIdHash> peeled(nba.begin(), nba.end());
    std::vector<Effect> effects;
    Group writers;
    std::size_t declaredStates = 0;
    for (const auto operation : operations) {
        const auto kind = graph.opKind(operation);
        if (!peeled.empty() && peeled.contains(operation))
            continue;
        const auto* event = analysis.find(operation);
        if (!event || analysis.event(event->selfEvent).kind == EventKind::Empty) {
            declaredStates += kind == dialect::grh::op::registerDecl || kind == dialect::grh::op::latch;
            continue;
        }
        if (effects.size() == kNoCensusNode)
            throw std::invalid_argument("Too many effects for the write and call census");
        const auto index = static_cast<EffectIndex>(effects.size());
        result.ownerByOp[operation.index] = index;
        if (isWrite(kind)) {
            const auto state = stateDeclaration(graph, operation);
            const auto guard = canonicalCopyRoot(graph, writeOperands(graph, operation).front());
            const auto order = readAttribute<int64_t>(graph, operation, "writerOrder").value();
            effects.push_back({operation, state, event->selfEvent, guard, order});
            writers.push_back(index);
        } else {
            const auto guard = isCall(kind) ? canonicalCopyRoot(graph, graph.opOperands(operation)[1]) : ValueId{};
            effects.push_back({operation, {}, event->selfEvent, guard, 0});
        }
    }
    const auto stateGroups = collectGroups(writers, [&](EffectIndex effect) {
        const auto& port = effects[effect];
        return std::pair{port.state.index, port.event};
    });
    std::size_t states = 0;
    std::size_t multiEventStates = 0;
    for (std::size_t first = 0; first < stateGroups.size();) {
        const auto state = effects[stateGroups[first].front()].state;
        std::size_t end = first + 1;
        while (end < stateGroups.size() && effects[stateGroups[end].front()].state == state)
            ++end;
        ++states;
        multiEventStates += end - first > 1;
        first = end;
    }

    OrderedGrouping grouping(effects, recordMergeRules);
    const auto guardGroupLimit = maxGuardGroupStates();
    const auto orderKey = [&](EffectIndex index) {
        const auto& effect = effects[index];
        return std::tuple{effect.state.index, effect.writerOrder, effect.operation.index};
    };
    std::ranges::sort(writers, {}, orderKey);
    for (std::size_t i = 1; i < writers.size(); ++i) {
        const auto prev = writers[i - 1];
        const auto next = writers[i];
        if (effects[prev].state == effects[next].state) {
            grouping.addEdge({prev, next, false});
            result.writerOrder.emplace_back(effects[prev].operation, effects[next].operation);
        }
    }
    Group externalOrder;
    Groups callGroups;
    std::size_t returningCalls = 0;
    std::size_t calls = 0;
    auto serial = kNoCensusNode;
    bool previousRelaxed = false;
    for (const auto operation : orderedEffects(graph)) {
        const auto at = result.ownerByOp[operation.index];
        if (at == kNoCensusNode)
            continue;
        const auto prev = externalOrder.empty() ? kNoCensusNode : externalOrder.back();
        const bool relaxed = simThreads > 1 && relaxEffectOrder(graph, operation, threadsDpi);
        if (!relaxed) {
            if (serial != kNoCensusNode) {
                grouping.addEdge({serial, at, true});
                result.callOrder.emplace_back(effects[serial].operation, operation);
            }
            serial = at;
        }
        // Only adjacent immediate tasks can share a relaxed group.
        const bool separate = prev != kNoCensusNode && (previousRelaxed != relaxed ||
            (relaxed && (graph.opKind(operation) != sim::op::systemTask ||
                         graph.opKind(effects[prev].operation) != sim::op::systemTask)));
        previousRelaxed = relaxed;
        externalOrder.push_back(at);
        if (!isCall(graph.opKind(operation)))
            continue;
        ++calls;
        const bool returns = !graph.opResults(operation).empty();
        returningCalls += returns;
        if (separate || (cut && prev != kNoCensusNode && cut->operation[operation.index] !=
            cut->operation[effects[prev].operation.index]) || prev == kNoCensusNode || callGroups.empty() || callGroups.back().back() != prev || returns ||
            !graph.opResults(effects[prev].operation).empty() || effects[at].event != effects[prev].event ||
            effects[at].guard != effects[prev].guard)
            callGroups.emplace_back();
        callGroups.back().push_back(at);
    }

    // Keep the writers of a state and event together so their private reads
    // precede the group's writes. The raw distributions are independent of order.
    std::array<GroupAttempts, 3> attempts{};
    for (const auto& group : stateGroups)
        grouping.attempt(group, EffectGroup::State, attempts[static_cast<std::size_t>(EffectGroup::State)]);

    // Writers are in priority order. Never match just the trailing reset
    // of a free-running state, or reorder two competing conditional writes.
    auto& guardAttempts = attempts[static_cast<std::size_t>(EffectGroup::Guard)];
    constexpr std::size_t maxGuards = 8;
    // Link writers backwards so each root still visits them in priority order.
    std::vector<EffectIndex> first(effects.size(), kNoCensusNode);
    std::vector<EffectIndex> next(effects.size());
    for (auto it = writers.rbegin(); it != writers.rend(); ++it)
        next[*it] = std::exchange(first[grouping.owner(*it)], *it);
    const auto conditional = [&](ValueId guard) {
        if (!guard) return false;
        const auto def = graph.valueDef(guard);
        return !def || graph.opKind(def) != dialect::grh::op::constant;
    };
    using Signature = std::vector<uint32_t>;
    std::map<std::pair<EventId, Signature>, Group> buckets;
    Signature signature;
    for (EffectIndex root = 0; root < first.size(); ++root) {
        if (first[root] == kNoCensusNode) continue;
        signature.clear();
        for (auto index = first[root]; index != kNoCensusNode; index = next[index]) {
            const auto guard = effects[index].guard;
            if (!conditional(guard)) {
                signature.clear();
                break;
            }
            if (signature.empty() || signature.back() != guard.index)
                signature.push_back(guard.index);
            if (signature.size() > maxGuards) break;
        }
        if (signature.empty() || signature.size() > maxGuards) {
            ++guardAttempts.excludedRoots;
            continue;
        }
        if (cut) signature.push_back(cut->operation[effects[root].operation.index]);
        auto key = std::pair{effects[root].event, std::move(signature)};
        auto [bucket, inserted] = buckets.try_emplace(std::move(key));
        if (!inserted) signature = std::move(key.second);
        bucket->second.push_back(root);
    }
    for (const auto& [signature, roots] : buckets) {
        for (std::size_t begin = 0; begin < roots.size();) {
            const auto end = begin + std::min(guardGroupLimit, roots.size() - begin);
            grouping.attempt(Group(roots.begin() + begin, roots.begin() + end), EffectGroup::Guard, guardAttempts);
            begin = end;
        }
    }
    for (const auto& group : callGroups)
        grouping.attempt(group, EffectGroup::Call, attempts[static_cast<std::size_t>(EffectGroup::Call)]);

    std::vector<uint32_t> compact(effects.size(), kNoCensusNode);
    const auto addEffect = [&](EffectIndex index) {
        const auto& effect = effects[index];
        const auto root = grouping.owner(index);
        auto& id = compact[root];
        if (id == kNoCensusNode) {
            id = static_cast<uint32_t>(result.nodes.size());
            result.nodes.push_back({effect.event, grouping.mergeRules(root), {}, {}});
        }
        result.nodes[id].effects.push_back(effect.operation);
        result.ownerByOp[effect.operation.index] = id;
    };
    for (const auto index : writers)
        addEffect(index);
    for (const auto index : externalOrder)
        addEffect(index);
    std::size_t writeNodes = 0;
    std::size_t callNodes = 0;
    for (const auto& node : result.nodes) {
        const auto kind = graph.opKind(node.effects.front());
        writeNodes += isWrite(kind);
        callNodes += isCall(kind);
    }

    if (writer) {
        writer->writeProperty("aggregation");
        writer->startObject();
        writer->writeProperty("same_state");
        writer->startObject();
        field(*writer, "declared_states", declaredStates);
        field(*writer, "states", states);
        field(*writer, "ports", writers.size());
        field(*writer, "groups", stateGroups.size());
        field(*writer, "multi_event_states", multiEventStates);
        writer->endObject();
        // Keep the raw per-port census independent of root eligibility.
        std::erase_if(writers, [&](EffectIndex index) { return !conditional(effects[index].guard); });
        writeGuardGroups(*writer, graph, effects, analysis, collectGroups(std::move(writers), [&](EffectIndex index) {
            return std::pair{effects[index].event, effects[index].guard.index};
        }));
        writer->writeProperty("calls");
        writer->startObject();
        field(*writer, "ports", calls);
        field(*writer, "groups", callGroups.size());
        field(*writer, "returning_singletons", returningCalls);
        writeSizes(*writer, callGroups);
        writer->endObject();
        writeRejections(*writer, graph, effects, attempts, grouping.rejection());
        writer->writeProperty("effect_nodes");
        writer->startObject();
        field(*writer, "total", result.nodes.size());
        field(*writer, "write", writeNodes);
        field(*writer, "call", callNodes);
        field(*writer, "other", result.nodes.size() - writeNodes - callNodes);
        writer->endObject();
    }
    absorbPrivateCones(writer, graph, cones, analysis, result);
    if (writer)
        writer->endObject();
    return result;
}

} // namespace wolvrix::lib::transform::partition
