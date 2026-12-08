#include "transform/grhsim-partition/partition.hpp"

#include "structure-phases.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "transform/grhsim-partition/agenda.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <bit>
#include <cmath>
#include <istream>
#include <limits>
#include <numeric>
#include <queue>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;

class GateLess {
public:
    bool operator()(const Gate& left, const Gate& right) const
    {
        return std::ranges::lexicographical_compare(left, right, {}, &OperationId::index, &OperationId::index);
    }
};

bool readsInCompute(const Graph& graph, ValueId value, OperationId operation)
{
    const auto args = graph.opOperands(operation);
    if (isDelayedDisplay(graph, operation))
        return std::ranges::find(args.first(2), value) != args.first(2).end();
    return true;
}
} // namespace

void coarsenGraph(const Graph& graph, Schedule& schedule, std::size_t, const guide::Model&)
{
    auto units = effectTopologicalOperations(graph);
    std::erase_if(units, [&](const auto op) {
        return schedule.cones.operations.at(op) != Cone::Compute;
    });
    schedule.units = std::move(units);
    StructurePhases{graph}.record("coarsenGraph", schedule.units);
}

namespace {

constexpr uint32_t noUnit = UINT32_MAX;

uint64_t hashSource(uint64_t value)
{
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}
} // namespace

void addSource(WakeSources& set, uint32_t index, bool state)
{
    // A bitwise-OR fingerprint makes a repeated source idempotent. Independent
    // lanes retain the set semantics through reconvergent data dependencies.
    const uint64_t key = static_cast<uint64_t>(index) * 2 + state;
    const auto hash = hashSource(key + UINT64_C(0x9e3779b97f4a7c15));
    for (std::size_t lane = 0; lane < set.size(); ++lane)
        set[lane] |= UINT64_C(1) << ((hash >> (lane * 8)) & 63);
}

void includeSources(WakeSources& into, const WakeSources& from)
{
    for (std::size_t lane = 0; lane < into.size(); ++lane)
        into[lane] |= from[lane];
}

std::size_t sourceWeight(const WakeSources& left, const WakeSources& right)
{
    double count = 0;
    for (std::size_t i = 0; i < left.size(); ++i) {
        const int occupied = std::popcount(right[i]);
        const int unique = std::popcount(left[i] & ~right[i]);
        if (occupied + unique == 64)
            return 256; // Saturation is not evidence of a cheap merge.
        count += std::log1p(static_cast<double>(unique) / (64 - occupied - unique)) /
                 -std::log1p(-1.0 / 64);
    }
    return static_cast<std::size_t>(std::round(count / left.size()));
}

namespace {
bool sameSources(const WakeSources& left, const WakeSources& right)
{
    // A saturated filter cannot distinguish broad cones. Only use equality
    // for fingerprints whose lanes still distinguish added sources.
    return left == right && std::ranges::all_of(left, [](uint64_t lane) {
        return std::popcount(lane) <= 20;
    });
}

long double sourceOverlap(const WakeSources& left, const WakeSources& right)
{
    unsigned common = 0;
    unsigned combined = 0;
    for (std::size_t lane = 0; lane < left.size(); ++lane) {
        common += std::popcount(left[lane] & right[lane]);
        combined += std::popcount(left[lane] | right[lane]);
    }
    return combined ? static_cast<long double>(common) / combined : 1.0L;
}

struct Unit {
    NodeKind kind = NodeKind::Combinational;
    uint32_t weight = 1;
    uint32_t component = 0;
    bool external = false;
};

struct Operand {
    uint32_t producer;
    uint32_t value;
};

bool profitableLegacyMerge(const Graph& graph, const Schedule& schedule, const Node& left, const Node& right,
                           const WakeSources& leftSources, const WakeSources& rightSources,
                           std::size_t leftWeight, std::size_t rightWeight)
{
    if (std::ranges::any_of(leftSources, [](uint64_t lane) { return std::popcount(lane) > 56; }) ||
        std::ranges::any_of(rightSources, [](uint64_t lane) { return std::popcount(lane) > 56; }))
        return false;
    // Each matching value loses one cross-node publication edge to the right
    // node, even when another node still consumes it.
    std::vector<uint32_t> operands;
    for (const auto member : right.members)
        for (const auto operand : graph.opOperands(member))
            operands.push_back(operand.index);
    std::ranges::sort(operands);
    std::size_t saved = 0;
    for (const auto member : left.members)
        for (const auto result : graph.opResults(member))
            saved += std::ranges::binary_search(operands, result.index);
    const auto overlap = schedule.fixedCost ? sourceOverlap(leftSources, rightSources) : 0.0L;
    // With no publication savings, only the entry credit can pay for extra wakes.
    if (!saved && !schedule.fixedCost)
        return false;
    const auto extra = static_cast<long double>(leftWeight) * sourceWeight(rightSources, leftSources) +
                       static_cast<long double>(rightWeight) * sourceWeight(leftSources, rightSources);
    const auto benefit = static_cast<long double>(schedule.boundaryCost) * saved + schedule.fixedCost * overlap;
    return benefit > schedule.wakeCost * extra;
}

struct MergeFrequency {
    long double both;
    long double leftOnly;
    long double rightOnly;
};

bool fitsCapacity(std::size_t capacity, std::size_t left, std::size_t right)
{
    return left <= capacity && right <= capacity - left;
}

MergeFrequency staticFrequency(const WakeSources& left, const WakeSources& right)
{
    const auto uniqueWithout = [](const WakeSources& sources, const WakeSources& other) {
        return sources == other ? std::size_t{0} : sourceWeight(sources, other);
    };
    const auto leftOnly = uniqueWithout(left, right);
    const auto rightOnly = uniqueWithout(right, left);
    const WakeSources empty{};
    const auto commonFrom = [](std::size_t total, std::size_t unique) {
        return total - std::min(total, unique);
    };
    const auto common = std::min(commonFrom(sourceWeight(left, empty), leftOnly),
                                 commonFrom(sourceWeight(right, empty), rightOnly));
    return {static_cast<long double>(common), static_cast<long double>(leftOnly), static_cast<long double>(rightOnly)};
}

bool saturatedSources(const WakeSources& sources)
{
    return std::ranges::any_of(sources, [](uint64_t lane) { return std::popcount(lane) > 56; });
}

template <typename T>
void sortUnique(std::vector<T>& values)
{
    std::ranges::sort(values);
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

using ProfileNodes = std::vector<uint32_t>;

class PartitionProfile {
public:
    PartitionProfile(const Graph& graph, std::istream& input)
    {
        std::string label;
        uint64_t evaluations;
        if (!(input >> label >> evaluations) || label != "evals" || !evaluations)
            throw std::invalid_argument("Invalid stage-two partition profile header");
        const auto operations = graph.operations();
        const auto maxOperation = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
        owners_.resize(static_cast<std::size_t>(maxOperation) + 1, noUnit);
        std::unordered_map<uint32_t, uint32_t> dense;
        for (;;) {
            input >> std::ws;
            if (input.eof())
                break;
            std::size_t ordinal;
            uint32_t id;
            uint64_t executions;
            if (!(input >> ordinal >> id >> executions) || !ordinal || ordinal > operations.size() ||
                executions > evaluations)
                throw std::invalid_argument("Invalid stage-two partition profile row");
            auto& owner = owners_[operations[ordinal - 1].index];
            if (owner != noUnit)
                throw std::invalid_argument("Repeated operation in stage-two partition profile");
            const auto [node, created] = dense.try_emplace(id, rates_.size());
            const auto rate = static_cast<long double>(executions) / evaluations;
            owner = node->second;
            if (created)
                rates_.push_back(rate);
            else if (rates_[owner] != rate)
                throw std::invalid_argument("Inconsistent node executions in stage-two partition profile");
        }
    }

    uint32_t owner(OperationId operation) const { return owners_[operation.index]; }

    MergeFrequency frequency(const ProfileNodes& left, const ProfileNodes& right) const
    {
        long double missCommon = 1;
        long double missLeft = 1;
        long double missRight = 1;
        auto l = left.begin();
        auto r = right.begin();
        while (l != left.end() || r != right.end()) {
            if (r == right.end() || (l != left.end() && *l < *r)) {
                missLeft *= 1 - rates_[*l++];
            } else if (l == left.end() || *r < *l) {
                missRight *= 1 - rates_[*r++];
            } else {
                missCommon *= 1 - rates_[*l++];
                ++r;
            }
        }
        // The same recorded node hits both groups. Separate recorded nodes
        // are treated as independent because the counters contain marginals.
        return {1 - missCommon + missCommon * (1 - missLeft) * (1 - missRight),
                missCommon * (1 - missLeft) * missRight, missCommon * missLeft * (1 - missRight)};
    }

private:
    std::vector<uint32_t> owners_;
    std::vector<long double> rates_;
};

void mergeProfiles(ProfileNodes& left, ProfileNodes& right)
{
    ProfileNodes combined;
    combined.reserve(left.size() + right.size());
    std::ranges::set_union(left, right, std::back_inserter(combined));
    left.swap(combined);
    right.clear();
}

bool profitableCostMerge(const Schedule& schedule, MergeFrequency frequency, std::size_t leftWeight,
                         std::size_t rightWeight, std::size_t saved)
{
    const auto extra = leftWeight * frequency.rightOnly + rightWeight * frequency.leftOnly;
    const auto publishSavings = saved * (frequency.leftOnly + frequency.both);
    return schedule.fixedCost * frequency.both + schedule.boundaryCost * publishSavings > schedule.wakeCost * extra;
}

class Owners {
public:
    explicit Owners(std::size_t count) : parent_(count)
    {
        std::iota(parent_.begin(), parent_.end(), 0u);
    }

    uint32_t find(uint32_t node)
    {
        while (parent_[node] != node) {
            parent_[node] = parent_[parent_[node]];
            node = parent_[node];
        }
        return node;
    }

    void join(uint32_t parent, uint32_t child) { parent_[child] = parent; }

private:
    std::vector<uint32_t> parent_;
};

std::size_t localValueEdges(const Node& right, uint32_t left, const std::vector<uint32_t>& positions,
                            const std::vector<uint32_t>& owners, Owners& unions,
                            const std::vector<std::size_t>& offsets, const std::vector<Operand>& inputs,
                            std::vector<uint32_t>& matched)
{
    matched.clear();
    for (const auto member : right.members) {
        const auto i = positions[member.index];
        for (auto j = offsets[i]; j < offsets[i + 1]; ++j) {
            const auto [producer, value] = inputs[j];
            if (producer != noUnit && unions.find(owners[producer]) == left)
                matched.push_back(value);
        }
    }
    sortUnique(matched);
    return matched.size();
}

// The dependency edges can keep old owners after a contraction. Contracting
// their endpoints through the disjoint-set map gives the current quotient DAG.
class CandidateGraph {
public:
    CandidateGraph(std::vector<std::vector<uint32_t>>&& successors, std::span<const uint32_t> order,
                   Owners& owners)
        : successors_(std::move(successors)), predecessors_(successors_.size()),
          ranks_(successors_.size()), marked_(successors_.size()), owners_(owners)
    {
        for (uint32_t rank = 0; rank < order.size(); ++rank)
            ranks_[order[rank]] = rank;
        for (uint32_t node = 0; node < successors_.size(); ++node) {
            sortUnique(successors_[node]);
            for (const auto other : successors_[node])
                predecessors_[other].push_back(node);
        }
    }

    uint32_t rank(uint32_t node) const { return ranks_[node]; }

    bool prepare(uint32_t left, uint32_t right, std::size_t searchBudget = 256)
    {
        earlier_.clear();
        later_.clear();
        const auto before = ranks_[left];
        const auto after = ranks_[right];
        mergedRank_ = after;
        const auto successorAfter = [&](uint32_t node) {
            node = owners_.find(node);
            return node == left || node == right || ranks_[node] > after;
        };
        if (std::ranges::all_of(successors_[left], successorAfter))
            return true;
        const auto predecessorBefore = [&](uint32_t node) {
            node = owners_.find(node);
            return node == left || node == right || ranks_[node] < before;
        };
        if (std::ranges::all_of(predecessors_[right], predecessorBefore)) {
            mergedRank_ = before;
            return true;
        }

        // Collect affected ancestors and descendants inside the rank interval.
        // Any intersection is an alternate path through a third node. A
        // search beyond the caller's budget leaves the candidate alone.
        std::size_t remaining = searchBudget;
        generation_ += 2;
        const auto visit = [&](auto& affected, const auto& edges, uint32_t root,
                               auto outside, uint64_t mark, uint64_t conflict) {
            const auto expand = [&](uint32_t node) {
                for (auto next : edges[node]) {
                    if (!remaining)
                        return false;
                    --remaining;
                    next = owners_.find(next);
                    if (next == left || next == right || outside(ranks_[next]) || marked_[next] == mark)
                        continue;
                    if (marked_[next] == conflict)
                        return false;
                    marked_[next] = mark;
                    affected.push_back(next);
                }
                return true;
            };
            if (!expand(root))
                return false;
            for (std::size_t index = 0; index < affected.size(); ++index)
                if (!expand(affected[index]))
                    return false;
            return true;
        };
        if (!visit(later_, successors_, left, [&](uint32_t r) { return r > after; },
                   generation_, generation_ + 1) ||
            !visit(earlier_, predecessors_, right, [&](uint32_t r) { return r < before; },
                   generation_ + 1, generation_))
            return false;
        slots_.clear();
        slots_.push_back(before);
        slots_.push_back(after);
        const auto byRank = [&](uint32_t a, uint32_t b) { return ranks_[a] < ranks_[b]; };
        std::ranges::sort(earlier_, byRank);
        std::ranges::sort(later_, byRank);
        for (const auto node : earlier_)
            slots_.push_back(ranks_[node]);
        for (const auto node : later_)
            slots_.push_back(ranks_[node]);
        std::ranges::sort(slots_);
        return true;
    }

    void contract(uint32_t parent, uint32_t child)
    {
        if (!earlier_.empty() || !later_.empty()) {
            auto slot = slots_.begin();
            for (const auto node : earlier_)
                ranks_[node] = *slot++;
            mergedRank_ = *slot++;
            for (const auto node : later_)
                ranks_[node] = *slot++;
        }
        ranks_[parent] = mergedRank_;
        owners_.join(parent, child);
        const auto combine = [&](auto& edges) {
            auto& live = edges[parent];
            auto& drained = edges[child];
            live.insert(live.end(), drained.begin(), drained.end());
            std::vector<uint32_t>{}.swap(drained);
        };
        combine(successors_);
        combine(predecessors_);
    }

private:
    std::vector<std::vector<uint32_t>> successors_;
    std::vector<std::vector<uint32_t>> predecessors_;
    std::vector<uint32_t> ranks_;
    std::vector<uint64_t> marked_;
    Owners& owners_;
    uint64_t generation_ = 0;
    uint32_t mergedRank_ = 0;
    std::vector<uint32_t> earlier_;
    std::vector<uint32_t> later_;
    std::vector<uint32_t> slots_;
};

enum class PartitionStep {
    InitialCombinational,
    InitialEffects,
    SameActivity,
    PrivateProducers,
    RebuildCombinational,
    AdjacentCost,
    GraphCost,
    CompactPartition,
    SplitActivity,
};

constexpr std::string_view decodeFamilyAction = "decodeFamilyMerge";
constexpr std::string_view sameSourceAction = "sameSourceMerge";
constexpr std::string_view sameActivityAction = "sameActivityMerge";
constexpr std::string_view privateProducerAction = "privateProducerMerge";
constexpr std::string_view adjacentCostAction = "adjacentCostMerge";
constexpr std::string_view graphCostAction = "graphCostMerge";
constexpr std::string_view splitActivityAction = "splitActivity";
constexpr std::string_view writeGroupAction = "writeGroup";
constexpr std::string_view callSingletonAction = "callSingleton";
constexpr std::string_view initialActions[] = {decodeFamilyAction, sameSourceAction};
constexpr std::string_view effectActions[] = {writeGroupAction, callSingletonAction};
constexpr std::string_view sameActivityActions[] = {sameActivityAction};
constexpr std::string_view privateActions[] = {privateProducerAction};
constexpr std::string_view adjacentActions[] = {adjacentCostAction};
constexpr std::string_view graphActions[] = {graphCostAction};
constexpr std::string_view splitActivityActions[] = {splitActivityAction};

constexpr AgendaStep<PartitionStep> partitionAgenda[] = {
    {PartitionStep::InitialCombinational, initialActions, CandidateSelection::All, AgendaStop::AfterScan},
    {PartitionStep::InitialEffects, effectActions, CandidateSelection::All, AgendaStop::AfterScan},
    {PartitionStep::SameActivity, sameActivityActions, CandidateSelection::All, AgendaStop::NoApplicableCandidate},
    {PartitionStep::PrivateProducers, privateActions, CandidateSelection::All, AgendaStop::AfterScan},
    {PartitionStep::RebuildCombinational, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {PartitionStep::AdjacentCost, adjacentActions, CandidateSelection::All, AgendaStop::AfterScan},
    {PartitionStep::GraphCost, graphActions, CandidateSelection::All, AgendaStop::AfterScan},
    {PartitionStep::CompactPartition, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {PartitionStep::SplitActivity, splitActivityActions, CandidateSelection::All, AgendaStop::AfterScan},
};

constexpr std::string_view partitionPhaseNames[] = {
    "InitialCombinational", "InitialEffects", "SameActivity", "PrivateProducers",
    "RebuildCombinational", "AdjacentCost", "GraphCost", "CompactPartition", "SplitActivity",
};

uint64_t lastSampleWord(guide::BitView bits)
{
    const auto tail = bits.samples % 64;
    const auto mask = tail ? (UINT64_C(1) << tail) - 1 : UINT64_MAX;
    return bits.words.back() & mask;
}

struct NeedHash {
    std::size_t operator()(guide::BitView bits) const
    {
        uint64_t hash = 0;
        for (const auto word : bits.words.first(bits.words.size() - 1))
            hash = hashSource(hash ^ word);
        return hashSource(hash ^ lastSampleWord(bits));
    }
};

struct NeedEqual {
    bool operator()(guide::BitView left, guide::BitView right) const
    {
        return lastSampleWord(left) == lastSampleWord(right) &&
               std::ranges::equal(left.words.first(left.words.size() - 1),
                                  right.words.first(right.words.size() - 1));
    }
};

struct ActivityTransfer {
    ValueId value;
    uint32_t producer;
    uint32_t consumer;
};

struct ActivitySplitCandidate {
    NodeId node;
    std::vector<uint32_t> memberGroups;
    uint32_t groups = 0;
    std::vector<ActivityTransfer> transfers;
    long double companionWorkSaved = 0;
    long double extraEntries = 0;
    long double extraTransfers = 0;
};

std::vector<uint32_t> orderSplitGroups(const ActivitySplitCandidate& candidate)
{
    std::vector<std::vector<uint32_t>> successors(candidate.groups);
    std::vector<std::size_t> indegree(candidate.groups);
    for (const auto& transfer : candidate.transfers) {
        if (transfer.producer == noUnit)
            continue;
        successors[transfer.producer].push_back(transfer.consumer);
        ++indegree[transfer.consumer];
    }
    std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<>> ready;
    for (uint32_t group = 0; group < candidate.groups; ++group)
        if (!indegree[group])
            ready.push(group);
    std::vector<uint32_t> order;
    order.reserve(candidate.groups);
    while (!ready.empty()) {
        const auto group = ready.top();
        ready.pop();
        order.push_back(group);
        for (const auto next : successors[group])
            if (!--indegree[next])
                ready.push(next);
    }
    return order;
}

SplitActivityMetrics splitActivity(const Graph& graph, Schedule& schedule, const ActionContext& context,
                                    const AgendaStep<PartitionStep>& step, std::span<const uint32_t> positions,
                                    std::span<const Unit> rows, bool apply)
{
    constexpr long double entryCost = 40;
    constexpr long double transferCost = 8;
    // No guard is introduced, so the w_guard=1 term is zero.
    const auto& model = context.model;
    const auto samples = model.sampleCount();
    const auto words = samples / 64 + (samples % 64 != 0);
    SplitActivityMetrics metrics;
    std::vector<uint32_t> groupOfUnit(rows.size(), noUnit);
    std::vector<Node> refined;
    if (apply)
        refined.reserve(schedule.nodes.size());
    std::vector<uint32_t> groupOrder;

    const auto considerNode = [&](NodeId index) -> std::optional<ActivitySplitCandidate> {
        const auto& node = schedule.nodes[index];
        if (node.members.empty())
            return std::nullopt;
        ++metrics.nodes;
        if (node.members.size() == 1) {
            ++metrics.signatures[1];
            return std::nullopt;
        }

        struct NeedClass {
            guide::BitView need;
            std::size_t members = 0;
            long double size = 0;
        };
        std::vector<NeedClass> classes;
        std::unordered_map<guide::BitView, uint32_t, NeedHash, NeedEqual> byNeed;
        ActivitySplitCandidate candidate{.node = index};
        candidate.memberGroups.reserve(node.members.size());
        for (const auto member : node.members) {
            const auto need = model.need(member);
            const auto [entry, inserted] = byNeed.try_emplace(need, classes.size());
            if (inserted)
                classes.push_back({need});
            auto& group = classes[entry->second];
            ++group.members;
            group.size += model.size(member);
            candidate.memberGroups.push_back(entry->second);
        }
        ++metrics.signatures[classes.size()];
        const auto component = rows[positions[node.members.front().index]].component;
        if (classes.size() < 2 || node.kind != NodeKind::Combinational || node.decodeFamily || !node.gate.empty() ||
            !std::ranges::all_of(node.members, [&](const OperationId member) {
                const auto effect = operationEffect(graph, member);
                return (effect == OpEffect::Pure || effect == OpEffect::ReadState) &&
                       rows[positions[member.index]].component == component;
            }))
            return std::nullopt;

        // Class IDs follow first appearance in the parent. Collapse small
        // classes into the first largest class; preserve member order.
        const auto largest = static_cast<std::size_t>(std::ranges::max_element(classes, {}, &NeedClass::members) -
                                                     classes.begin());
        std::vector<uint32_t> childForClass(classes.size(), noUnit);
        for (std::size_t group = 0; group < classes.size(); ++group)
            if (group == largest || classes[group].members >= schedule.splitActivityMinMembers)
                childForClass[group] = candidate.groups++;
        if (candidate.groups < 2)
            return std::nullopt;
        for (auto& child : childForClass)
            if (child == noUnit)
                child = childForClass[largest];

        std::vector<uint64_t> parentWake(words);
        std::vector<uint64_t> childWake(candidate.groups * words);
        std::vector<long double> childSize(candidate.groups);
        for (std::size_t group = 0; group < classes.size(); ++group) {
            const auto child = childForClass[group];
            childSize[child] += classes[group].size;
            for (std::size_t word = 0; word < words; ++word) {
                const auto bits = classes[group].need.words[word];
                parentWake[word] |= bits;
                childWake[child * words + word] |= bits;
            }
        }
        const auto parentEntries = guide::count({parentWake, samples});
        candidate.extraEntries = -static_cast<long double>(parentEntries);
        for (uint32_t child = 0; child < candidate.groups; ++child) {
            const auto wake = std::span<const uint64_t>(childWake).subspan(child * words, words);
            const auto childEntries = guide::count({wake, samples});
            // Every member's need is a subset of both wake sets and cancels
            // when subtracting the two weighted companion counts.
            candidate.companionWorkSaved += childSize[child] * (parentEntries - childEntries);
            candidate.extraEntries += childEntries;
        }
        for (std::size_t i = 0; i < node.members.size(); ++i) {
            auto& child = candidate.memberGroups[i];
            child = childForClass[child];
            groupOfUnit[positions[node.members[i].index]] = child;
        }
        for (std::size_t i = 0; i < node.members.size(); ++i) {
            const auto child = candidate.memberGroups[i];
            for (const auto value : graph.opOperands(node.members[i])) {
                const auto producer = positions[graph.valueDef(value).index];
                if (producer != noUnit && groupOfUnit[producer] != child)
                    candidate.transfers.push_back({value, groupOfUnit[producer], child});
            }
        }
        for (const auto member : node.members)
            groupOfUnit[positions[member.index]] = noUnit;
        const auto transferKey = [](const ActivityTransfer& transfer) {
            return std::pair{transfer.value.index, transfer.consumer};
        };
        std::ranges::sort(candidate.transfers, {}, transferKey);
        const auto repeated = std::ranges::unique(candidate.transfers, {}, transferKey);
        candidate.transfers.erase(repeated.begin(), repeated.end());
        ValueId previousExternal;
        for (const auto& transfer : candidate.transfers) {
            // An outside Compute producer already sent the value to the old
            // parent, so only its second and subsequent children are new.
            if (transfer.producer == noUnit && previousExternal != transfer.value) {
                previousExternal = transfer.value;
                continue;
            }
            candidate.extraTransfers += guide::count(model.chg(transfer.value));
        }
        return candidate;
    };

    const Action split{
        splitActivityAction,
        [&](const ActionContext&, const ActivitySplitCandidate& candidate) {
            ++metrics.positive;
            metrics.positiveMembers += candidate.memberGroups.size();
            // A split can only add a cycle entirely inside the old owner:
            // a path through other owners already crossed the old boundary.
            groupOrder = orderSplitGroups(candidate);
            if (groupOrder.size() != candidate.groups) {
                ++metrics.rejectedCycles;
                return false;
            }
            return true;
        },
        [&](const ActionContext&, const ActivitySplitCandidate& candidate) {
            return candidate.companionWorkSaved - entryCost * candidate.extraEntries -
                   transferCost * candidate.extraTransfers;
        },
        [&](const ActivitySplitCandidate& candidate) {
            ++metrics.accepted;
            metrics.acceptedMembers += candidate.memberGroups.size();
            metrics.addedNodes += candidate.groups - 1;
            metrics.companionWorkSaved += candidate.companionWorkSaved;
            metrics.extraEntries += candidate.extraEntries;
            metrics.extraTransfers += candidate.extraTransfers;
            if (apply) {
                const auto& members = schedule.nodes[candidate.node].members;
                std::vector<Node> children(candidate.groups);
                for (std::size_t i = 0; i < members.size(); ++i)
                    children[candidate.memberGroups[i]].members.push_back(members[i]);
                for (const auto group : groupOrder)
                    refined.push_back(std::move(children[group]));
            }
        },
    };
    // All retained groups are single classes except the largest. Its folded
    // classes remain below the threshold, so a second scan has no new split.
    runCandidates<ActivitySplitCandidate>(step, context, split, [&](auto consider) {
        for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
            const auto candidate = considerNode(node);
            const bool accepted = candidate && consider(*candidate);
            if (apply && !accepted)
                refined.push_back(std::move(schedule.nodes[node]));
        }
    });
    if (apply)
        schedule.nodes = std::move(refined);
    return metrics;
}

} // namespace

void partitionGraph(const Graph& graph, Schedule& schedule, std::size_t threads, std::istream* profileInput,
                    const guide::Model& model)
{
    const auto capacity = schedule.capacityLimit();
    const bool legacy = schedule.partitionMode == PartitionMode::Legacy;
    const auto& units = schedule.units;
    schedule.nodes.clear();
    schedule.compute.clear();
    schedule.states.clear();
    schedule.boundaries.clear();
    schedule.copies.clear();
    schedule.decodeFamilies.clear();
    schedule.duplicateMetrics.reset();
    schedule.epsilon = 0.0;
    auto& metrics = schedule.partitionMetrics;
    metrics = {.units = units.size()};
    StructurePhases phases(graph);
    if (units.empty())
        return;
    if (units.size() >= noUnit)
        throw std::invalid_argument("Too many stage-two partition units");
    const auto operations = graph.operations();
    const auto maxOp = std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<uint32_t> positions(static_cast<std::size_t>(maxOp) + 1, noUnit);
    for (uint32_t i = 0; i < units.size(); ++i)
        positions[units[i].index] = i;

    const auto fits = [&](std::size_t left, std::size_t right) {
        return fitsCapacity(capacity, left, right);
    };
    const auto unitKind = [](OperationKind kind) {
        if (isWrite(kind))
            return NodeKind::Write;
        if (isCall(kind))
            return NodeKind::Call;
        return NodeKind::Combinational;
    };
    const ActionContext context{schedule, model};
    using Step = AgendaStep<PartitionStep>;
    // Node IDs break ties between independent effects in the order pass.
    const auto initialEffects = [&](const Step& step) {
        std::map<uint32_t, std::map<Gate, NodeId, GateLess>> writers;
        const Action writeGroup{
            writeGroupAction,
            [&](const ActionContext&, OperationId operation) { return isWrite(graph.opKind(operation)); },
            alwaysWorthwhile,
            [&](OperationId operation) {
                auto gate = eventGate(graph, operation);
                const auto state = stateDeclaration(graph, operation);
                const auto [entry, inserted] = writers[state.index].try_emplace(gate, schedule.nodes.size());
                if (inserted)
                    schedule.nodes.push_back({NodeKind::Write, std::move(gate), {}});
                schedule.nodes[entry->second].members.push_back(operation);
            },
        };
        const Action callSingleton{
            callSingletonAction,
            [&](const ActionContext&, OperationId operation) { return isCall(graph.opKind(operation)); },
            alwaysWorthwhile,
            [&](OperationId operation) {
                schedule.nodes.push_back({NodeKind::Call, eventGate(graph, operation), {operation}});
            },
        };
        const bool groupWrites = step.enables(writeGroup.name);
        const bool createCalls = step.enables(callSingleton.name);
        for (const auto operation : units) {
            if (groupWrites && tryAction(context, writeGroup, operation))
                continue;
            if (createCalls)
                tryAction(context, callSingleton, operation);
        }
    };

    const auto packCombinational = [&] {
        std::vector<NodeKind> kinds(units.size());
        std::vector<uint8_t> external(units.size());
        std::vector<uint32_t> intervals(units.size());
        uint32_t interval = 0;
        for (std::size_t i = 0; i < units.size(); ++i) {
            const auto operation = units[i];
            kinds[i] = unitKind(graph.opKind(operation));
            external[i] = operationEffect(graph, operation) == OpEffect::External;
            intervals[i] = interval;
            if (kinds[i] != NodeKind::Combinational || external[i])
                ++interval;
        }

        // The shared input is available at the first comparison. Bring its
        // family's later literal definitions forward before placing the atom.
        std::vector<NodeId> familyOf(units.size(), noNode);
        std::vector<uint32_t> firstMember;
        std::vector<uint32_t> literalAnchor(units.size(), noUnit);
        for (auto& family : readDecodeFamilies(graph)) {
            auto first = noUnit;
            uint32_t last = 0;
            for (const auto& entry : family.rows) {
                const auto position = positions[entry.operation.index];
                if (position == noUnit) {
                    last = noUnit;
                    break;
                }
                first = std::min(first, position);
                last = std::max(last, position);
            }
            if (last == noUnit || intervals[first] != intervals[last])
                continue;
            const auto id = schedule.decodeFamilies.size();
            for (const auto& entry : family.rows) {
                familyOf[positions[entry.operation.index]] = id;
                for (const auto value : graph.opOperands(entry.operation)) {
                    if (value == family.input)
                        continue;
                    const auto position = positions[graph.valueDef(value).index];
                    if (position != noUnit && position > first)
                        literalAnchor[position] = std::min(literalAnchor[position], first);
                }
            }
            firstMember.push_back(first);
            metrics.units -= family.rows.size() - 1;
            schedule.decodeFamilies.push_back(std::move(family));
        }
        std::vector<std::vector<OperationId>> literals(schedule.decodeFamilies.size());
        std::vector<std::vector<OperationId>> comparisons(schedule.decodeFamilies.size());
        for (std::size_t i = 0; i < units.size(); ++i) {
            if (literalAnchor[i] != noUnit)
                literals[familyOf[literalAnchor[i]]].push_back(units[i]);
            if (familyOf[i] != noNode)
                comparisons[familyOf[i]].push_back(units[i]);
        }

        std::size_t packed = 0;
        const auto append = [&](OperationId operation) {
            if (!packed || !fits(packed, 1)) {
                schedule.nodes.push_back({NodeKind::Combinational, {}, {}});
                packed = 0;
            }
            schedule.nodes.back().members.push_back(operation);
            ++packed;
        };
        for (std::size_t i = 0; i < units.size(); ++i) {
            if (const auto id = familyOf[i]; id != noNode) {
                if (firstMember[id] == i) {
                    for (const auto literal : literals[id])
                        append(literal);
                    schedule.nodes.push_back({NodeKind::Combinational, {}, std::move(comparisons[id]), id});
                    packed = 0;
                }
            } else if (kinds[i] != NodeKind::Combinational) {
                packed = 0;
            } else if (external[i]) {
                schedule.nodes.push_back({NodeKind::Combinational, {}, {units[i]}});
                packed = 0;
            } else if (literalAnchor[i] == noUnit) {
                append(units[i]);
            }
        }
    };
    if (schedule.partitionMode == PartitionMode::Pack) {
        packCombinational();
        phases.record("InitialCombinational", schedule);
        phases.recordInitialExamples(schedule);
        const Step effects{PartitionStep::InitialEffects, effectActions, CandidateSelection::All, AgendaStop::AfterScan};
        initialEffects(effects);
        phases.record("InitialEffects", schedule);
        return;
    }

    std::vector<Unit> rows(units.size());
    // Count dependencies first, then allocate their packed CSR rows once.
    // State read contributions use declaration identity. Other sources use
    // value identity, which distinguishes individually published held results.
    std::vector<std::size_t> offsets(units.size() + 1);
    simplify::parallelFor(units.size(), threads, [&](std::size_t i) {
        auto& row = rows[i];
        const auto operation = units[i];
        const auto kind = graph.opKind(operation);
        row.external = operationEffect(graph, operation) == OpEffect::External;
        row.kind = unitKind(kind);
        if (kind == simplify::fixedPoint) {
            const auto name = readAttribute<std::string>(graph, operation, "bodyGraph").value();
            const auto* body = graph.owner().findGraph(name);
            if (!body)
                throw std::invalid_argument("Missing fixed-point body " + name);
            row.weight = std::max<std::size_t>(1, body->operations().size());
        }
        if (row.kind == NodeKind::Combinational && !row.external)
            offsets[i + 1] = graph.opOperands(operation).size();
    });
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    std::vector<Operand> inputs(offsets.back());
    std::vector<WakeSources> sources(units.size());
    simplify::parallelFor(units.size(), threads, [&](std::size_t i) {
        const auto operation = units[i];
        const auto& row = rows[i];
        if (row.kind != NodeKind::Combinational || row.external)
            return;
        const auto operands = graph.opOperands(operation);
        for (std::size_t j = 0; j < operands.size(); ++j)
            inputs[offsets[i] + j] = {positions[graph.valueDef(operands[j]).index], operands[j].index};
        if (isRead(graph.opKind(operation)))
            addSource(sources[i], stateDeclaration(graph, operation).index, true);
    });
    metrics.dependencyOperands = inputs.size();
    metrics.sourceBytes = positions.capacity() * sizeof(positions[0]) + rows.capacity() * sizeof(Unit) +
                          offsets.capacity() * sizeof(offsets[0]) + inputs.capacity() * sizeof(Operand) +
                          sources.capacity() * sizeof(WakeSources);
    uint32_t component = 0;
    for (uint32_t i = 0; i < units.size(); ++i) {
        auto& row = rows[i];
        if (row.external || row.kind == NodeKind::Call) {
            row.component = ++component;
            ++component;
            continue;
        }
        row.component = component;
        for (auto j = offsets[i]; j < offsets[i + 1]; ++j) {
            const auto [producer, value] = inputs[j];
            if (producer != noUnit && rows[producer].kind == NodeKind::Combinational &&
                !rows[producer].external)
                includeSources(sources[i], sources[producer]);
            else
                addSource(sources[i], value, false);
        }
        // Within an effect interval source sets grow along every pure edge.
        // Equal source hashes can therefore be made adjacent in a valid order.
    }

    std::vector<uint32_t> ordered;
    ordered.reserve(units.size());
    for (uint32_t i = 0; i < units.size(); ++i)
        if (rows[i].kind == NodeKind::Combinational)
            ordered.push_back(i);
    const auto key = [&](uint32_t i) {
        // Bitwise inclusion implies lexicographic ordering. Dependencies with
        // equal fingerprints retain their original topological positions.
        return std::tuple{rows[i].component, sources[i], i};
    };
    std::ranges::sort(ordered, [&](uint32_t left, uint32_t right) { return key(left) < key(right); });
    std::vector<std::size_t> weights;
    std::vector<WakeSources> nodeSources;
    std::vector<uint32_t> nodeComponents;
    std::vector<uint8_t> movable;
    const auto registerNode = [&](NodeKind kind, Gate gate, uint32_t i) {
        const auto& row = rows[i];
        schedule.nodes.push_back({kind, std::move(gate), {}});
        weights.push_back(0);
        nodeSources.push_back(sources[i]);
        nodeComponents.push_back(row.component);
        movable.push_back(!row.external && row.weight <= capacity);
    };
    using MergePair = std::pair<uint32_t, uint32_t>;
    const auto mergeCombinationalNodes = [&](uint32_t left, uint32_t right) {
        auto& destination = schedule.nodes[left].members;
        auto& current = schedule.nodes[right].members;
        destination.insert(destination.end(), current.begin(), current.end());
        std::vector<OperationId>{}.swap(current);
        weights[left] += weights[right];
        includeSources(nodeSources[left], nodeSources[right]);
    };
    const auto initialCombinational = [&](const Step& step) {
        std::vector<uint32_t> decoder;
        if (step.enables(decodeFamilyAction)) {
            auto candidates = readDecodeFamilies(graph);
            if (!candidates.empty())
                decoder.resize(units.size(), noUnit);
            for (auto& family : candidates) {
                uint32_t first = noUnit;
                for (const auto& entry : family.rows) {
                    const auto i = positions[entry.operation.index];
                    if (i == noUnit) {
                        first = noUnit;
                        break;
                    }
                    if (first == noUnit || key(i) < key(first))
                        first = i;
                }
                if (first == noUnit)
                    continue;
                // Anchor the family at its earliest member. All operand producers
                // must already be available there and effects must keep their order.
                const bool atomic = std::ranges::all_of(family.rows, [&](const auto& entry) {
                    const auto i = positions[entry.operation.index];
                    if (rows[i].component != rows[first].component)
                        return false;
                    return std::ranges::all_of(std::span(inputs).subspan(offsets[i], offsets[i + 1] - offsets[i]),
                        [&](const Operand& operand) {
                            const auto producer = operand.producer;
                            return producer == noUnit || rows[producer].kind != NodeKind::Combinational ||
                                   rows[producer].external || key(producer) < key(first);
                        });
                });
                if (!atomic)
                    continue;
                for (const auto& entry : family.rows)
                    decoder[positions[entry.operation.index]] = static_cast<uint32_t>(schedule.decodeFamilies.size());
                metrics.units -= family.rows.size() - 1;
                schedule.decodeFamilies.push_back(std::move(family));
            }
        }
        std::vector<NodeId> decodeNodes(schedule.decodeFamilies.size(), noNode);
        const Action decodeFamilyMerge{
            decodeFamilyAction,
            alwaysLegal, // Families were validated above.
            alwaysWorthwhile,
            [&](uint32_t i) {
                const auto family = decoder[i];
                auto& node = decodeNodes[family];
                if (node == noNode) {
                    node = schedule.nodes.size();
                    registerNode(rows[i].kind, {}, i);
                    schedule.nodes[node].decodeFamily = family;
                    weights[node] = 1;
                    movable[node] = false;
                }
                schedule.nodes[node].members.push_back(units[i]);
            },
        };
        const Action sameSourceMerge{
            sameSourceAction,
            [&](const ActionContext& current, uint32_t i) {
                const auto& row = rows[i];
                return !current.partition.nodes.empty() && movable.back() && !row.external &&
                       nodeComponents.back() == row.component &&
                       (current.partition.unboundedSameSource || fits(weights.back(), row.weight)) &&
                       sameSources(nodeSources.back(), sources[i]);
            },
            alwaysWorthwhile,
            [&](uint32_t i) {
                schedule.nodes.back().members.push_back(units[i]);
                weights.back() += rows[i].weight;
                ++metrics.sourceMerges;
            },
        };
        // Start a new node for a unit that neither action can place. The
        // interleaved scan determines both the next candidate and node IDs.
        const bool foldSameSource = step.enables(sameSourceMerge.name);
        for (const auto i : ordered) {
            if (!decoder.empty() && decoder[i] != noUnit) {
                tryAction(context, decodeFamilyMerge, i);
            } else if (!foldSameSource || !tryAction(context, sameSourceMerge, i)) {
                registerNode(rows[i].kind, {}, i);
                schedule.nodes.back().members.push_back(units[i]);
                weights.back() += rows[i].weight;
            }
        }
    };
    const auto sameActivity = [&](const Step& step) {
        if (!schedule.sameActivity || !model.sampleCount())
            return;

        auto& activity = metrics.sameActivity.emplace();
        activity.before = activity.after = schedule.nodes.size();
        const auto combCount = std::ranges::find_if(schedule.nodes, [](const Node& node) {
            return node.kind != NodeKind::Combinational;
        }) - schedule.nodes.begin();
        std::vector<uint32_t> initialOwners(units.size());
        std::vector<std::span<const uint64_t>> needs;
        needs.reserve(units.size());
        for (const auto unit : units)
            needs.push_back(model.need(unit).words);
        const auto equalNeed = [&](uint32_t left, uint32_t right) {
            return std::ranges::equal(needs[left], needs[right]);
        };
        std::vector<uint8_t> protectedOwner(schedule.nodes.size());
        std::vector<uint8_t> uniformNeed(schedule.nodes.size());
        for (uint32_t owner = 0; owner < schedule.nodes.size(); ++owner) {
            const auto& node = schedule.nodes[owner];
            const auto first = positions[node.members.front().index];
            protectedOwner[owner] = node.kind != NodeKind::Combinational || node.decodeFamily ||
                                    rows[first].external;
            uniformNeed[owner] = true;
            for (const auto member : node.members) {
                const auto unit = positions[member.index];
                initialOwners[unit] = owner;
                uniformNeed[owner] &= equalNeed(first, unit);
            }
        }

        std::vector<std::vector<uint32_t>> dependenciesByOwner(combCount);
        std::vector<MergePair> adjacent;
        for (uint32_t right = 0; right < units.size(); ++right) {
            const auto operation = units[right];
            auto operands = graph.opOperands(operation);
            if (isDelayedDisplay(graph, operation))
                operands = operands.first(2);
            for (const auto operand : operands) {
                const auto left = positions[graph.valueDef(operand).index];
                if (left == noUnit)
                    continue;
                const auto before = initialOwners[left];
                const auto after = initialOwners[right];
                if (before != after && before < combCount && after < combCount)
                    dependenciesByOwner[before].push_back(after);
                if (equalNeed(left, right))
                    adjacent.emplace_back(left, right);
            }
        }
        sortUnique(adjacent);
        activity.adjacentPairs = adjacent.size();

        // Initial combinational IDs are topological. Writes have no value
        // results, and the effect interval separates the owners of calls.
        std::vector<uint32_t> topological(combCount);
        std::iota(topological.begin(), topological.end(), 0u);
        Owners merged(schedule.nodes.size());
        CandidateGraph dependencies(std::move(dependenciesByOwner), topological, merged);
        enum class Refusal { None, ProtectedOwner, MixedNeed, EffectInterval, Capacity, AlternatePath };
        const auto refusal = [&](const MergePair& candidate) {
            const auto [left, right] = candidate;
            if (protectedOwner[left] || protectedOwner[right])
                return Refusal::ProtectedOwner;
            if (!uniformNeed[left] || !uniformNeed[right])
                return Refusal::MixedNeed;
            if (nodeComponents[left] != nodeComponents[right])
                return Refusal::EffectInterval;
            if (!fits(weights[left], weights[right]))
                return Refusal::Capacity;
            if (!dependencies.prepare(left, right, std::numeric_limits<std::size_t>::max()))
                return Refusal::AlternatePath;
            return Refusal::None;
        };
        const auto ownerKey = [](const MergePair& candidate) {
            const auto [left, right] = candidate;
            return (static_cast<uint64_t>(left) << 32) | right;
        };
        std::unordered_map<uint64_t, Refusal> checked;
        const Action sameActivityMerge{
            sameActivityAction,
            [&](const ActionContext&, const MergePair& candidate) {
                const auto reason = refusal(candidate);
                checked.emplace(ownerKey(candidate), reason);
                return reason == Refusal::None;
            },
            alwaysWorthwhile,
            [&](const MergePair& candidate) {
                const auto [left, right] = candidate;
                dependencies.contract(left, right);
                mergeCombinationalNodes(left, right);
                --activity.after;
            },
        };
        runCandidates<MergePair>(step, context, sameActivityMerge, [&](auto consider) {
            checked.clear();
            for (const auto [left, right] : adjacent) {
                const MergePair candidate{merged.find(initialOwners[left]), merged.find(initialOwners[right])};
                if (candidate.first != candidate.second && !checked.contains(ownerKey(candidate)))
                    consider(candidate);
            }
        });
        // The final scan found no more contractions. Count the remaining
        // refusals once per ordered owner pair in that partition.
        for (const auto& [key, reason] : checked) {
            switch (reason) {
            case Refusal::ProtectedOwner: ++activity.protectedOwner; break;
            case Refusal::MixedNeed: ++activity.mixedNeed; break;
            case Refusal::EffectInterval: ++activity.effectInterval; break;
            case Refusal::Capacity: ++activity.capacity; break;
            case Refusal::AlternatePath: ++activity.alternatePath; break;
            case Refusal::None: break;
            }
        }
        for (const auto [left, right] : adjacent) {
            const auto before = initialOwners[left];
            const auto after = initialOwners[right];
            if (before == after)
                ++activity.alreadyTogether;
            else if (merged.find(before) == merged.find(after))
                ++activity.broughtTogether;
        }
    };

    // Reverse order moves a private producer to its common consumer without
    // inserting an alternate path between the two nodes. Outside-Compute and
    // phase-visible users still require the value to be published.
    struct PrivateProducer {
        uint32_t unit;
        uint32_t source;
        uint32_t destination;
    };
    std::vector<uint32_t> owners;
    const auto privateProducers = [&](const Step& step) {
        owners.resize(units.size(), noUnit);
        for (uint32_t node = 0; node < schedule.nodes.size(); ++node)
            for (const auto member : schedule.nodes[node].members)
                owners[positions[member.index]] = node;
        const std::unordered_set<ValueId, ValueIdHash> visible(schedule.cones.visible.begin(),
                                                              schedule.cones.visible.end());
        const auto uniqueConsumer = [&](OperationId operation) {
            uint32_t destination = noUnit;
            for (const auto value : graph.opResults(operation)) {
                if (visible.contains(value))
                    return noUnit;
                for (const auto& use : graph.valueUsers(value)) {
                    const auto index = positions[use.operation.index];
                    if (index == noUnit || (destination != noUnit && destination != owners[index]))
                        return noUnit;
                    destination = owners[index];
                }
            }
            return destination;
        };
        const Action privateProducerMerge{
            privateProducerAction,
            [&](const ActionContext& current, const PrivateProducer& candidate) {
                const auto [i, source, destination] = candidate;
                return destination != noUnit && source != destination && movable[destination] &&
                       current.partition.nodes[destination].kind == NodeKind::Combinational &&
                       nodeComponents[destination] == nodeComponents[source] &&
                       fits(weights[destination], rows[i].weight);
            },
            alwaysWorthwhile,
            [&](const PrivateProducer& candidate) {
                const auto [i, source, destination] = candidate;
                owners[i] = destination;
                weights[source] -= rows[i].weight;
                weights[destination] += rows[i].weight;
                ++metrics.privateMerges;
            },
        };
        runCandidates<PrivateProducer>(step, context, privateProducerMerge, [&](auto consider) {
            for (auto it = ordered.rbegin(); it != ordered.rend(); ++it) {
                const auto i = *it;
                const auto operation = units[i];
                const auto source = owners[i];
                if (movable[source] && graph.opKind(operation) != simplify::fixedPoint)
                    consider({i, source, uniqueConsumer(operation)});
            }
        });
    };
    std::size_t combCount = 0;
    std::vector<std::vector<uint32_t>> successors;
    std::vector<uint32_t> topological;
    const auto rebuildCombinational = [&] {
        for (uint32_t node = 0; node < weights.size(); ++node)
            schedule.nodes[node].members.clear();
        const bool rebuildSources = !legacy || schedule.fixedCost;
        if (rebuildSources)
            std::ranges::fill(nodeSources, WakeSources{});
        for (uint32_t i = 0; i < units.size(); ++i) {
            const auto owner = owners[i];
            if (rows[i].kind != NodeKind::Combinational)
                continue;
            schedule.nodes[owner].members.push_back(units[i]);
            if (rebuildSources)
                includeSources(nodeSources[owner], sources[i]);
        }

        // Moving a producer can require reordering its new node against its old
        // neighbors. A stable Kahn order restores that ordering before contracting.
        combCount = std::ranges::find_if(schedule.nodes, [](const Node& node) {
            return node.kind != NodeKind::Combinational;
        }) - schedule.nodes.begin();
        std::vector<uint32_t> indegree(combCount);
        successors.resize(combCount);
        for (const auto i : ordered) {
            const auto node = owners[i];
            for (auto j = offsets[i]; j < offsets[i + 1]; ++j) {
                const auto producer = inputs[j].producer;
                if (producer == noUnit || rows[producer].kind != NodeKind::Combinational)
                    continue;
                const auto before = owners[producer];
                if (before != node) {
                    successors[before].push_back(node);
                    ++indegree[node];
                }
            }
        }
        std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<>> ready;
        std::size_t expected = 0;
        for (uint32_t node = 0; node < combCount; ++node) {
            if (schedule.nodes[node].members.empty())
                continue;
            ++expected;
            if (!indegree[node])
                ready.push(node);
        }
        topological.reserve(expected);
        while (!ready.empty()) {
            const auto node = ready.top();
            ready.pop();
            topological.push_back(node);
            for (const auto next : successors[node])
                if (!--indegree[next])
                    ready.push(next);
        }
        if (topological.size() != expected)
            throw std::logic_error("Cyclic stage-two combination partition");
    };

    std::optional<PartitionProfile> profile;
    std::vector<ProfileNodes> profileNodes;
    std::optional<Owners> unions;
    std::vector<uint32_t> matched;
    const auto validCostPair = [&](uint32_t left, uint32_t right) {
        return movable[left] && movable[right] && nodeComponents[left] == nodeComponents[right] &&
               fits(weights[left], weights[right]);
    };
    const auto profitable = [&](const ActionContext& current, const MergePair& candidate) {
        const auto [left, right] = candidate;
        if (legacy)
            return profitableLegacyMerge(graph, current.partition, schedule.nodes[left], schedule.nodes[right],
                                         nodeSources[left], nodeSources[right], weights[left], weights[right]);
        const bool measured = profile && !profileNodes[left].empty() && !profileNodes[right].empty();
        if (!measured && (saturatedSources(nodeSources[left]) || saturatedSources(nodeSources[right])))
            return false;
        const auto frequency = measured ? profile->frequency(profileNodes[left], profileNodes[right])
                                        : staticFrequency(nodeSources[left], nodeSources[right]);
        const auto extra = weights[left] * frequency.rightOnly + weights[right] * frequency.leftOnly;
        if (schedule.fixedCost * frequency.both > schedule.wakeCost * extra)
            return true;
        // A matching producer value represents one removed publication edge
        // even when it remains published to another owner.
        const auto saved = localValueEdges(schedule.nodes[right], left, positions, owners, *unions, offsets,
                                           inputs, matched);
        return profitableCostMerge(schedule, frequency, weights[left], weights[right], saved);
    };
    const auto mergeMembers = [&](uint32_t left, uint32_t right) {
        mergeCombinationalNodes(left, right);
        if (profile)
            mergeProfiles(profileNodes[left], profileNodes[right]);
        ++metrics.beneficialMerges;
    };
    const auto adjacentCost = [&](const Step& step) {
        if (profileInput) {
            profile.emplace(graph, *profileInput);
            profileNodes.resize(combCount);
            for (const auto node : topological) {
                auto& hits = profileNodes[node];
                for (const auto member : schedule.nodes[node].members) {
                    const auto owner = profile->owner(member);
                    if (owner != noUnit)
                        hits.push_back(owner);
                }
                sortUnique(hits);
            }
        }
        unions.emplace(schedule.nodes.size());
        if (!legacy && schedule.partitionMode != PartitionMode::Adjacent &&
            schedule.partitionMode != PartitionMode::Graph)
            return;
        const Action adjacentCostMerge{
            adjacentCostAction,
            alwaysLegal, // Consecutive owners in the current topological order.
            profitable,
            [&](const MergePair& candidate) {
                const auto [left, right] = candidate;
                unions->join(left, right);
                mergeMembers(left, right);
            },
        };
        runCandidates<MergePair>(step, context, adjacentCostMerge, [&](auto consider) {
            uint32_t previous = noUnit;
            for (const auto node : topological) {
                if (schedule.nodes[node].members.empty())
                    continue;
                if (previous == noUnit || !validCostPair(previous, node) || !consider({previous, node}))
                    previous = node;
            }
        });
    };

    const auto graphCost = [&](const Step& step) {
        if (schedule.partitionMode != PartitionMode::Graph)
            return;
        // Rebase the original order after adjacent contraction. Each direct
        // dependency is a candidate, and consumers of the same SSA value can
        // also be candidates even when they are not consecutive in the order.
        std::vector<std::pair<uint32_t, uint32_t>> pairs;
        for (const auto node : topological) {
            sortUnique(successors[node]);
            for (const auto next : successors[node])
                pairs.emplace_back(node, next);
        }
        for (const auto operation : units) {
            for (const auto value : graph.opResults(operation)) {
                std::vector<uint32_t> consumers;
                const auto uses = graph.valueUsers(value);
                if (uses.size() < 2)
                    continue;
                for (const auto& use : uses) {
                    const auto i = positions[use.operation.index];
                    if (i != noUnit && rows[i].kind == NodeKind::Combinational && movable[owners[i]])
                        consumers.push_back(owners[i]);
                }
                sortUnique(consumers);
                // Consecutive consumers of a shared value give linear
                // candidates even for a source that fans out to thousands.
                for (std::size_t i = 1; i < consumers.size(); ++i)
                    pairs.emplace_back(std::minmax(consumers[i - 1], consumers[i]));
            }
        }
        sortUnique(pairs);
        std::vector<std::vector<uint32_t>> contracted(combCount);
        for (const auto node : topological) {
            const auto from = unions->find(node);
            for (const auto next : successors[node]) {
                const auto to = unions->find(next);
                if (from != to)
                    contracted[from].push_back(to);
            }
        }
        std::erase_if(topological, [&](uint32_t node) { return schedule.nodes[node].members.empty(); });
        CandidateGraph dependencies(std::move(contracted), topological, *unions);
        const Action graphCostMerge{
            graphCostAction,
            [&](const ActionContext&, const MergePair& candidate) {
                return dependencies.prepare(candidate.first, candidate.second);
            },
            profitable,
            [&](const MergePair& candidate) {
                const auto [left, right] = candidate;
                dependencies.contract(left, right);
                mergeMembers(left, right);
            },
        };
        runCandidates<MergePair>(step, context, graphCostMerge, [&](auto consider) {
            for (const auto [first, second] : pairs) {
                auto left = unions->find(first);
                auto right = unions->find(second);
                if (left == right)
                    continue;
                if (dependencies.rank(left) > dependencies.rank(right))
                    std::swap(left, right);
                if (validCostPair(left, right))
                    consider({left, right});
            }
        });
        std::erase_if(topological, [&](uint32_t node) { return schedule.nodes[node].members.empty(); });
        std::ranges::sort(topological, {}, [&](uint32_t node) { return dependencies.rank(node); });
        // Rank updates can interleave members from the two owners. Recover
        // the original SSA order within each final owner.
        for (const auto node : topological)
            std::ranges::sort(schedule.nodes[node].members, {}, [&](OperationId operation) {
                return positions[operation.index];
            });
    };
    const auto compactPartition = [&] {
        std::vector<Node> compacted;
        compacted.reserve(schedule.nodes.size());
        for (const auto node : topological)
            if (!schedule.nodes[node].members.empty())
                compacted.push_back(std::move(schedule.nodes[node]));
        for (std::size_t i = combCount; i < schedule.nodes.size(); ++i)
            compacted.push_back(std::move(schedule.nodes[i]));
        schedule.nodes = std::move(compacted);
    };
    runAgenda(std::span<const Step>{partitionAgenda}, [&](const Step& step) {
        switch (step.work) {
        case PartitionStep::InitialCombinational: initialCombinational(step); break;
        case PartitionStep::InitialEffects: initialEffects(step); break;
        case PartitionStep::SameActivity:
            sameActivity(step);
            if (schedule.splitActivity && metrics.sameActivity) {
                const Step census{PartitionStep::SplitActivity, splitActivityActions,
                                  CandidateSelection::All, AgendaStop::AfterScan};
                metrics.splitActivityCensus = splitActivity(graph, schedule, context, census, positions, rows, false);
            }
            break;
        case PartitionStep::PrivateProducers: privateProducers(step); break;
        case PartitionStep::RebuildCombinational: rebuildCombinational(); break;
        case PartitionStep::AdjacentCost: adjacentCost(step); break;
        case PartitionStep::GraphCost: graphCost(step); break;
        case PartitionStep::CompactPartition: compactPartition(); break;
        case PartitionStep::SplitActivity:
            if (schedule.splitActivity && model.sampleCount())
                metrics.splitActivity = splitActivity(graph, schedule, context, step, positions, rows, true);
            break;
        }
        const auto phase = partitionPhaseNames[static_cast<std::size_t>(step.work)];
        if (step.work == PartitionStep::PrivateProducers) {
            phases.recordOwned(phase, schedule, owners);
        } else {
            phases.record(phase, schedule);
        }
        if (step.work == PartitionStep::InitialCombinational && phases.hasExamples()) {
            phases.recordInitialExamples(schedule, [&](OperationId operation) {
                const auto position = positions[operation.index];
                return StructurePhases::InitialSource{rows[position].component, sources[position]};
            });
        }
    });
}

void buildBoundaries(const Graph& graph, Schedule& schedule, std::size_t threads)
{
    const auto operations = graph.operations();
    const auto maxOperationIndex = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<NodeId> owners(static_cast<std::size_t>(maxOperationIndex) + 1, noNode);
    for (NodeId node = 0; node < schedule.nodes.size(); ++node)
        for (const auto operation : schedule.nodes[node].members)
            owners[operation.index] = node;
    const auto values = graph.values();
    const auto maxValueIndex = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
    constexpr uint8_t event = 1, output = 2, nba = 4;
    std::vector<uint8_t> flags(static_cast<std::size_t>(maxValueIndex) + 1);
    for (const auto operation : schedule.cones.event)
        for (const auto value : graph.opOperands(operation))
            flags[value.index] |= event;
    for (const auto operation : schedule.cones.output)
        for (const auto value : graph.opOperands(operation))
            flags[value.index] |= output;
    for (const auto& port : graph.outputPorts())
        flags[port.value.index] |= output;
    for (const auto& port : graph.inoutPorts()) {
        flags[port.out.index] |= output;
        flags[port.oe.index] |= output;
    }
    for (const auto operation : operations)
        if (isDelayedDisplay(graph, operation))
            for (const auto value : graph.opOperands(operation).subspan(2))
                flags[value.index] |= output;
    for (const auto& state : schedule.states)
        for (const auto operation : state.nba)
            for (const auto value : graph.opOperands(operation))
                flags[value.index] |= nba;

    constexpr std::size_t batchSize = 65536;
    std::vector<Boundary> rows(std::min(values.size(), batchSize));
    schedule.boundaries.clear();
    for (std::size_t first = 0; first < values.size(); first += batchSize) {
        const auto count = std::min(batchSize, values.size() - first);
        simplify::parallelFor(count, threads, [&](std::size_t i) {
            auto& row = rows[i];
            row = {};
            const auto value = values[first + i];
            row.producer = owners[graph.valueDef(value).index];
            for (const auto& user : graph.valueUsers(value)) {
                const auto consumer = owners[user.operation.index];
                if (consumer != noNode && consumer != row.producer &&
                    readsInCompute(graph, value, user.operation))
                    row.consumers.push_back(consumer);
            }
            std::ranges::sort(row.consumers);
            row.consumers.erase(std::unique(row.consumers.begin(), row.consumers.end()), row.consumers.end());
            row.event = flags[value.index] & event;
            row.output = flags[value.index] & output;
            row.nba = flags[value.index] & nba;
            if (!row.consumers.empty() || row.nba ||
                (row.producer != noNode && (row.event || row.output)))
                row.value = value;
        });
        for (std::size_t i = 0; i < count; ++i)
            if (rows[i].value)
                schedule.boundaries.push_back(std::move(rows[i]));
    }
}

Stats collectStats(const Graph& graph, const Schedule& schedule)
{
    Stats stats;
    for (const auto& boundary : schedule.boundaries) {
        if (boundary.producer != noNode)
            stats.edges += boundary.consumers.size();
    }
    std::unordered_set<int64_t> writeGroups;
    for (const auto& node : schedule.nodes) {
        switch (node.kind) {
            case NodeKind::Combinational: ++stats.combinational; break;
            case NodeKind::Write: {
                ++stats.writes;
                ++stats.writeSizes[node.members.size()];
                std::optional<int64_t> group;
                std::size_t writers = 0;
                std::size_t annotated = 0;
                bool homogeneous = true;
                for (const auto op : node.members) {
                    if (!isWrite(graph.opKind(op)))
                        continue;
                    ++writers;
                    const auto memberGroup = readAttribute<int64_t>(graph, op, simplify::writeGroupAttr);
                    if (!memberGroup)
                        continue;
                    ++annotated;
                    if (!group)
                        group = memberGroup;
                    else
                        homogeneous &= group == memberGroup;
                }
                if (!annotated)
                    break;
                if (!homogeneous || writers != annotated) {
                    stats.mixedGroupWrites += annotated;
                } else if (writers == 1) {
                    ++stats.singletonGroupWrites;
                } else {
                    writeGroups.insert(*group);
                    stats.groupedWrites += writers;
                    ++stats.writeGroupNodes;
                }
                break;
            }
            case NodeKind::Call: ++stats.calls; break;
        }
        ++stats.sizes[node.members.size()];
    }
    stats.writeGroups = writeGroups.size();
    for (const auto& state : schedule.states) {
        if (!state.nba.empty()) {
            ++stats.nbaStates;
            for (const auto op : state.nba)
                stats.nbaGroupWrites += readAttribute<int64_t>(graph, op, simplify::writeGroupAttr).has_value();
        }
    }
    return stats;
}

} // namespace wolvrix::lib::transform::partition
