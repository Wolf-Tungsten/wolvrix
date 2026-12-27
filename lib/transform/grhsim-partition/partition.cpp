#include "transform/grhsim-partition/partition.hpp"

#include "effect-census.hpp"
#include "state-cut.hpp"
#include "structure-phases.hpp"
#include "structure.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "transform/grhsim-partition/agenda.hpp"
#include "transform/grhsim-partition/mtask.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "../grhsim-simplify/local-rules.hpp"

#include <bit>
#include <cmath>
#include <istream>
#include <iterator>
#include <limits>
#include <numeric>
#include <queue>
#include <ranges>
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

namespace op = dialect::grh::op;

bool foldsIntoStaticSlice(const Graph& graph, OperationId producer, OperationId reader, ValueId result)
{
    // S-14: restrict to scalar concatenation and NOT, with a native result
    // so that a known constant in the reader also makes the producer dead.
    if (graph.valueWidth(result) <= 64 || graph.opKind(reader) != op::sliceStatic)
        return false;
    const auto sliced = graph.opResults(reader).front();
    if (!simplify::nativeScalar(graph, sliced))
        return false;
    const auto low = readAttribute<int64_t>(graph, reader, "sliceStart").value();
    const auto width = graph.valueWidth(sliced);
    if (low < 0 || low >= graph.valueWidth(result) || width > graph.valueWidth(result) - low)
        return false;
    const auto args = graph.opOperands(producer);
    if (!std::ranges::all_of(args, [&](ValueId value) { return simplify::scalarLogic(graph, value); }))
        return false;
    if (graph.opKind(producer) == op::bitNot)
        return graph.valueWidth(args.front()) >= low + width;
    if (graph.opKind(producer) != op::concat)
        return false;
    int64_t offset = 0;
    for (const auto value : args | std::views::reverse) {
        const auto next = offset + graph.valueWidth(value);
        if (offset <= low && low + width <= next)
            return true;
        offset = next;
    }
    return false;
}

uint32_t inlineReader(const Graph& graph, OperationId producer, std::span<const uint32_t> positions,
                      const simplify::LocalValueSet& protectedValues, bool keepDeclared)
{
    const auto kind = graph.opKind(producer);
    if (kind != op::assign && kind != op::concat && kind != op::bitNot)
        return noUnit;
    const auto results = graph.opResults(producer);
    if (results.size() != 1)
        return noUnit;
    const auto result = results.front();
    if (operationEffect(graph, producer) != OpEffect::Pure ||
        !simplify::scalarLogic(graph, result) || protectedValues.contains(result) ||
        graph.valueIsInput(result) || graph.valueIsOutput(result) || graph.valueIsInout(result) ||
        (keepDeclared && (graph.isDeclaredSymbol(graph.valueSymbol(result)) ||
                          graph.isDeclaredSymbol(graph.operationSymbol(producer)))))
        return noUnit;
    const auto users = graph.valueUsers(result);
    if (users.empty())
        return noUnit;
    const auto reader = users.front().operation;
    const auto position = positions[reader.index];
    if (position == noUnit || graph.opKind(reader) == simplify::fixedPoint ||
        operationEffect(graph, reader) != OpEffect::Pure ||
        !std::ranges::all_of(users, [&](const ValueUser& user) { return user.operation == reader; }))
        return noUnit;
    if (kind == op::assign) {
        // S-16: a native same-type copy becomes a local value alias.
        const auto arg = graph.opOperands(producer).front();
        if (simplify::nativeScalar(graph, result) && graph.sameValueType(arg, result))
            return position;
    } else if (users.size() == 1 && foldsIntoStaticSlice(graph, producer, reader, result)) {
        return position;
    }
    return noUnit;
}

bool nativeExpression(const Graph& graph, OperationId operation)
{
    const auto results = graph.opResults(operation);
    return results.size() == 1 && graph.opKind(operation) != simplify::fixedPoint &&
           operationEffect(graph, operation) == OpEffect::Pure && simplify::nativeScalar(graph, results.front());
}

uint32_t expressionReader(const Graph& graph, OperationId producer, std::span<const uint32_t> positions,
                          const simplify::LocalValueSet& protectedValues, bool keepDeclared)
{
    const auto result = graph.opResults(producer).front();
    if (protectedValues.contains(result) || graph.valueIsInput(result) || graph.valueIsOutput(result) ||
        graph.valueIsInout(result) || (keepDeclared && (graph.isDeclaredSymbol(graph.valueSymbol(result)) ||
                          graph.isDeclaredSymbol(graph.operationSymbol(producer)))))
        return noUnit;
    const auto users = graph.valueUsers(result);
    return users.size() == 1 ? positions[users.front().operation.index] : noUnit;
}

template <typename SourceCost>
bool profitableLegacyMerge(const Graph& graph, const Schedule& schedule, const Node& left, const Node& right,
                           SourceCost sourceCost,
                           std::size_t leftWeight, std::size_t rightWeight)
{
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
    // With no publication savings, only the entry credit can pay for extra wakes.
    if (!saved && !schedule.fixedCost)
        return false;
    const auto [overlap, leftOnly, rightOnly] = sourceCost();
    const auto extra = static_cast<long double>(leftWeight) * rightOnly +
                       static_cast<long double>(rightWeight) * leftOnly;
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

using WakeSourceId = uint64_t;
using WakeSourceSetId = uint32_t;

class ExactWakeSources {
public:
    std::size_t size() const { return sets_.size(); }

    std::span<const WakeSourceId> get(WakeSourceSetId id) const
    {
        const auto& set = sets_[id];
        return std::span(values_).subspan(set.offset, set.size);
    }

    const WakeSources& orderingFingerprint(WakeSourceSetId id) const { return sets_[id].orderingFingerprint; }

    std::size_t bytes() const
    {
        return sets_.capacity() * sizeof(Set) + values_.capacity() * sizeof(WakeSourceId) +
               ids_.capacity() * sizeof(WakeSourceSetId) + scratch_.capacity() * sizeof(WakeSourceId);
    }

    void add(WakeSourceSetId& into, uint32_t index, bool state)
    {
        const WakeSourceId source = static_cast<WakeSourceId>(index) * 2 + state;
        const auto current = get(into);
        const auto position = std::ranges::lower_bound(current, source);
        if (position != current.end() && *position == source)
            return;
        scratch_.assign(current.begin(), position);
        scratch_.push_back(source);
        scratch_.insert(scratch_.end(), position, current.end());
        auto fingerprint = orderingFingerprint(into);
        addSource(fingerprint, index, state);
        into = intern(scratch_, fingerprint);
    }

    void include(WakeSourceSetId& into, WakeSourceSetId from)
    {
        if (into == from || !from)
            return;
        if (!into) {
            into = from;
            return;
        }
        const auto left = get(into);
        const auto right = get(from);
        scratch_.clear();
        std::ranges::set_union(left, right, std::back_inserter(scratch_));
        if (scratch_.size() == left.size())
            return;
        if (scratch_.size() == right.size()) {
            into = from;
            return;
        }
        auto fingerprint = orderingFingerprint(into);
        includeSources(fingerprint, orderingFingerprint(from));
        into = intern(scratch_, fingerprint);
    }

    MergeFrequency frequency(WakeSourceSetId left, WakeSourceSetId right) const
    {
        const auto leftSources = get(left);
        const auto rightSources = get(right);
        auto l = leftSources.begin();
        auto r = rightSources.begin();
        std::size_t common = 0;
        if (left == right)
            common = leftSources.size();
        else {
            while (l != leftSources.end() && r != rightSources.end()) {
                if (*l < *r) {
                    ++l;
                } else if (*r < *l) {
                    ++r;
                } else {
                    ++l;
                    ++r;
                    ++common;
                }
            }
        }
        return {static_cast<long double>(common), static_cast<long double>(leftSources.size() - common),
                static_cast<long double>(rightSources.size() - common)};
    }

private:
    struct Set {
        std::size_t offset;
        std::size_t size;
        uint64_t hash;
        WakeSources orderingFingerprint;
    };

    WakeSourceSetId intern(std::span<const WakeSourceId> sources, const WakeSources& fingerprint)
    {
        uint64_t hash = sources.size();
        for (const auto source : sources)
            hash = (hash ^ source) * UINT64_C(0x100000001b3);
        hash = hashSource(hash);
        if (sets_.size() > ids_.size() / 2) {
            ids_.assign(ids_.size() * 2, 0);
            for (WakeSourceSetId id = 1; id < sets_.size(); ++id) {
                auto index = sets_[id].hash & (ids_.size() - 1);
                while (ids_[index])
                    index = (index + 1) & (ids_.size() - 1);
                ids_[index] = id;
            }
        }
        auto index = hash & (ids_.size() - 1);
        while (const auto id = ids_[index]) {
            if (sets_[id].hash == hash && std::ranges::equal(sources, get(id)))
                return id;
            index = (index + 1) & (ids_.size() - 1);
        }
        if (sets_.size() >= noUnit)
            throw std::length_error("Too many distinct partition wake-source sets");
        const auto id = static_cast<WakeSourceSetId>(sets_.size());
        sets_.push_back({values_.size(), sources.size(), hash, fingerprint});
        values_.insert(values_.end(), sources.begin(), sources.end());
        ids_[index] = id;
        return id;
    }

    std::vector<Set> sets_{{0, 0, 0, {}}};
    std::vector<WakeSourceId> values_;
    std::vector<WakeSourceSetId> ids_ = std::vector<WakeSourceSetId>(16);
    std::vector<WakeSourceId> scratch_;
};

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
    TopoMinCut,
    SplitActivity,
};

struct TopoBox {
    uint32_t first;
    uint32_t end;
    std::size_t members;
};

void chooseTopoBoxes(const Graph& graph, std::span<const Node> run, uint32_t first,
                     std::span<const uint32_t> positions, std::span<const uint32_t> owners,
                     std::span<const std::size_t> nodeCapacity,
                     std::span<const std::vector<uint32_t>> inlineReaders,
                     std::size_t capacity, std::vector<TopoBox>& boxes,
                     std::span<const uint32_t> activityChanges = {})
{
    if (run.size() == 1) {
        boxes.push_back({first, first + 1, run.front().members.size()});
        return;
    }
    const auto end = first + static_cast<uint32_t>(run.size());
    const auto cost = [&](uint32_t i) {
        return nodeCapacity.empty() ? run[i].members.size() : nodeCapacity[first + i];
    };
    std::size_t totalMembers = 0;
    std::size_t totalCost = 0;
    for (uint32_t i = 0; i < run.size(); ++i) {
        totalMembers += run[i].members.size();
        totalCost += cost(i);
        if (!inlineReaders.empty())
            totalCost -= std::ranges::lower_bound(inlineReaders[first + i], end) - inlineReaders[first + i].begin();
    }
    if (totalCost <= capacity) {
        boxes.push_back({first, end, totalMembers});
        return;
    }

    // A value stops crossing nodes exactly when its producer and every
    // Compute reader share a box. By topological order, only the last reader
    // matters. Values with readers beyond this run always cross a box.
    std::vector<std::vector<uint32_t>> lastReaders(run.size());
    for (uint32_t i = 0; i < run.size(); ++i) {
        auto& readers = lastReaders[i];
        for (const auto member : run[i].members) {
            for (const auto value : graph.opResults(member)) {
                auto last = first + i;
                for (const auto& use : graph.valueUsers(value)) {
                    const auto position = positions[use.operation.index];
                    if (position == noUnit || owners[position] == last ||
                        (use.operandIndex >= 2 && isDelayedDisplay(graph, use.operation)))
                        continue;
                    last = std::max(last, owners[position]);
                    if (last >= end)
                        break;
                }
                if (last > first + i && last < end)
                    readers.push_back(last - first);
            }
        }
        std::ranges::sort(readers);
    }

    struct Prefix {
        std::size_t saved;
        uint32_t boxCount;
        uint32_t previous;
        std::size_t members;
        std::size_t mixedBoundaries;
    };
    // For a box ending at j, count the values internalized by each extra
    // producer brought into the window. Charge each value at its producer.
    std::vector<Prefix> best(run.size() + 1);
    std::size_t windowBegin = 0;
    std::size_t windowMembers = 0;
    std::vector<std::size_t> internal(run.size());
    std::vector<std::size_t> internalInline(inlineReaders.empty() ? 0 : run.size());
    for (uint32_t j = 1; j <= run.size(); ++j) {
        if (inlineReaders.empty()) {
            windowMembers += cost(j - 1);
            while (windowMembers > capacity)
                windowMembers -= cost(windowBegin++);
        }
        auto& current = best[j];
        current.boxCount = noUnit;
        std::size_t members = 0;
        std::size_t boxCost = 0;
        std::size_t saved = 0;
        for (uint32_t i = j; i-- > windowBegin;) {
            if (!inlineReaders.empty()) {
                const auto& readers = inlineReaders[first + i];
                auto& count = internalInline[i];
                while (count < readers.size() && readers[count] < first + j)
                    ++count;
                // Prepending a node only discounts its own members. Extending
                // the right edge can also discount earlier members.
                boxCost += cost(i) - count;
                if (boxCost > capacity)
                    break;
            }
            members += run[i].members.size();
            const auto& readers = lastReaders[i];
            auto& count = internal[i];
            while (count < readers.size() && readers[count] < j)
                ++count;
            saved += count;
            const auto candidate = best[i].saved + saved;
            const auto boxCount = best[i].boxCount + 1;
            // With equal publications and box count, prefer cutting between different needs.
            const auto mixed = best[i].mixedBoundaries +
                (activityChanges.empty() ? 0 : activityChanges[first + j - 1] - activityChanges[first + i]);
            if (candidate > current.saved ||
                (candidate == current.saved && (boxCount < current.boxCount ||
                 (boxCount == current.boxCount && mixed <= current.mixedBoundaries)))) {
                // The scan visits smaller predecessors last.
                current = {candidate, boxCount, i, members, mixed};
            }
        }
    }
    const auto boxStart = boxes.size();
    for (uint32_t j = run.size(); j > 0; j = best[j].previous)
        boxes.push_back({first + best[j].previous, first + j, best[j].members});
    std::ranges::reverse(std::span(boxes).subspan(boxStart));
}

constexpr std::string_view decodeFamilyAction = "decodeFamilyMerge";
constexpr std::string_view sameSourceAction = "sameSourceMerge";
constexpr std::string_view sameActivityAction = "sameActivityMerge";
constexpr std::string_view privateProducerAction = "privateProducerMerge";
constexpr std::string_view adjacentCostAction = "adjacentCostMerge";
constexpr std::string_view graphCostAction = "graphCostMerge";
constexpr std::string_view topoMinCutAction = "topoMinCutMerge";
constexpr std::string_view splitActivityAction = "splitActivity";
constexpr std::string_view writeGroupAction = "writeGroup";
constexpr std::string_view callSingletonAction = "callSingleton";
constexpr std::string_view initialActions[] = {decodeFamilyAction, sameSourceAction};
constexpr std::string_view effectActions[] = {writeGroupAction, callSingletonAction};
constexpr std::string_view sameActivityActions[] = {sameActivityAction};
constexpr std::string_view privateActions[] = {privateProducerAction};
constexpr std::string_view adjacentActions[] = {adjacentCostAction};
constexpr std::string_view graphActions[] = {graphCostAction};
constexpr std::string_view topoMinCutActions[] = {topoMinCutAction};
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
    {PartitionStep::TopoMinCut, topoMinCutActions, CandidateSelection::All, AgendaStop::AfterScan},
    {PartitionStep::SplitActivity, splitActivityActions, CandidateSelection::All, AgendaStop::AfterScan},
};

constexpr std::string_view partitionPhaseNames[] = {
    "InitialCombinational", "InitialEffects", "SameActivity", "PrivateProducers",
    "RebuildCombinational", "AdjacentCost", "GraphCost", "CompactPartition", "TopoMinCut", "SplitActivity",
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

void formSemanticNodes(const Graph& graph, Schedule& schedule, std::span<const uint32_t> positions,
                       std::span<const ValueId> visibleValues, bool buildNodes = true)
{
    const auto& units = schedule.units;
    auto& roots = schedule.semanticOwners;
    roots.resize(units.size());
    std::iota(roots.begin(), roots.end(), 0u);
    std::vector<uint32_t> intervals(units.size());
    std::vector<uint8_t> expression(units.size());
    uint32_t interval = 0;
    for (uint32_t i = 0; i < units.size(); ++i) {
        const auto operation = units[i];
        const auto effect = operationEffect(graph, operation);
        intervals[i] = interval;
        expression[i] = (effect == OpEffect::Pure || effect == OpEffect::ReadState) &&
                        graph.opKind(operation) != simplify::fixedPoint;
        if (!expression[i])
            ++interval;
    }

    // A decode family with one common input and literal comparisons is an
    // indivisible semantic result bank. Its literals stay outside the bank.
    std::vector<uint32_t> decoder(units.size(), noUnit);
    for (auto& family : readDecodeFamilies(graph)) {
        const auto first = positions[family.rows.front().operation.index];
        if (first == noUnit || !std::ranges::all_of(family.rows, [&](const auto& row) {
                const auto at = positions[row.operation.index];
                return at != noUnit && intervals[at] == intervals[first];
            }))
            continue;
        for (const auto& row : family.rows) {
            const auto at = positions[row.operation.index];
            roots[at] = first;
            expression[at] = false;
            decoder[at] = static_cast<uint32_t>(schedule.decodeFamilies.size());
        }
        schedule.decodeFamilies.push_back(std::move(family));
    }

    // All ports updating one state on the same gate implement one update.
    std::map<uint32_t, std::map<Gate, uint32_t, GateLess>> updates;
    for (uint32_t i = 0; i < units.size(); ++i) {
        if (isWrite(graph.opKind(units[i]))) {
            auto& gates = updates[stateDeclaration(graph, units[i]).index];
            roots[i] = gates.try_emplace(eventGate(graph, units[i]), i).first->second;
        }
    }

    // Reverse topological order resolves the destination of an entire
    // expression in one pass. Multiple direct readers are private when their
    // results already belong to the same downstream semantic node.
    const simplify::LocalValueSet visible(visibleValues.begin(), visibleValues.end());
    for (uint32_t i = static_cast<uint32_t>(units.size()); i-- > 0;) {
        const auto operation = units[i];
        const auto results = graph.opResults(operation);
        if (!expression[i] || results.size() != 1)
            continue;
        const auto result = results.front();
        const auto users = graph.valueUsers(result);
        if (visible.contains(result) || graph.valueIsOutput(result) || graph.valueIsInout(result) ||
            users.empty())
            continue;
        uint32_t destination = noUnit;
        for (const auto& use : users) {
            const auto at = positions[use.operation.index];
            if (at == noUnit || at <= i || !expression[at] || intervals[i] != intervals[at] ||
                (destination != noUnit && destination != roots[at])) {
                destination = noUnit;
                break;
            }
            destination = roots[at];
        }
        if (destination != noUnit)
            roots[i] = destination;
    }

    if (!buildNodes)
        return;

    std::vector<uint32_t> nodes(units.size(), noUnit);
    for (uint32_t i = 0; i < units.size(); ++i) {
        const auto root = roots[i];
        if (nodes[root] == noUnit) {
            const auto op = units[root];
            const auto kind = graph.opKind(op);
            Node node;
            if (isWrite(kind) || isCall(kind)) {
                node.kind = isWrite(kind) ? NodeKind::Write : NodeKind::Call;
                node.gate = eventGate(graph, op);
            }
            if (decoder[i] != noUnit)
                node.decodeFamily = decoder[i];
            nodes[root] = static_cast<uint32_t>(schedule.nodes.size());
            schedule.nodes.push_back(std::move(node));
        }
        schedule.nodes[nodes[root]].members.push_back(units[i]);
    }
}

} // namespace

std::vector<std::uint32_t> collectSemanticOwnersForCensus(const Graph& graph, const Cones& cones)
{
    const auto operations = graph.operations();
    if (operations.empty())
        return {};
    Schedule analysis;
    analysis.units = effectTopologicalOperations(graph);
    std::erase_if(analysis.units, [&](auto operation) { return cones.operations.at(operation) != Cone::Compute; });
    if (analysis.units.size() >= noUnit)
        throw std::invalid_argument("Too many semantic partition units");
    const auto maxOp = std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<uint32_t> positions(static_cast<std::size_t>(maxOp) + 1, noUnit);
    for (uint32_t i = 0; i < analysis.units.size(); ++i)
        positions[analysis.units[i].index] = i;
    formSemanticNodes(graph, analysis, positions, cones.visible, false);
    for (uint32_t i = 0; i < analysis.units.size(); ++i)
        positions[analysis.units[i].index] = analysis.units[analysis.semanticOwners[i]].index;
    return positions;
}

void packOrderedSemanticNodes(const Graph& graph, Schedule& schedule, const guide::Model& model,
                              std::span<const std::size_t> rootWeights)
{
    if (schedule.nodes.empty())
        return;
    // The legalizer has already decided NBA independently of K. Consecutive
    // vertices in its final order can be contracted without introducing a cycle.
    const auto& units = schedule.units;
    const auto operations = graph.operations();
    const auto maxOp = std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<uint32_t> positions(static_cast<std::size_t>(maxOp) + 1, noUnit);
    for (uint32_t i = 0; i < units.size(); ++i)
        positions[units[i].index] = i;
    std::vector<uint32_t> owners(units.size(), noUnit);
    std::vector<Node> ordered;
    ordered.reserve(schedule.compute.size());
    std::vector<uint8_t> packable;
    std::vector<std::size_t> unitCost;
    unitCost.reserve(schedule.compute.size());
    std::vector<uint32_t> activityChanges;
    if (model.sampleCount())
        activityChanges.reserve(schedule.compute.size());
    guide::BitView previous;
    for (const auto id : schedule.compute) {
        auto& node = schedule.nodes[id];
        const auto roots = rootWeights.empty() ? 1 : rootWeights[id];
        unitCost.push_back(roots);
        if (roots > schedule.capacityLimit())
            node.oversizedSemanticRoots = roots;
        bool ordinary = !node.decodeFamily && node.kind != NodeKind::Call && !node.oversizedSemanticRoots;
        for (const auto member : node.members) {
            owners[positions[member.index]] = static_cast<uint32_t>(ordered.size());
            if (node.kind == NodeKind::Combinational && operationEffect(graph, member) == OpEffect::External)
                ordinary = false;
        }
        if (model.sampleCount()) {
            const auto root = schedule.semanticOwners[positions[node.members.front().index]];
            const auto need = model.need(units[root]);
            const bool change = !activityChanges.empty() && !std::ranges::equal(previous.words, need.words);
            activityChanges.push_back(activityChanges.empty() ? 0u : activityChanges.back() + change);
            previous = need;
        }
        packable.push_back(ordinary);
        ordered.push_back(std::move(node));
    }

    std::vector<TopoBox> boxes;
    for (uint32_t first = 0; first < ordered.size();) {
        auto end = first + 1;
        while (packable[first] && end < ordered.size() && packable[end] &&
               ordered[first].kind == ordered[end].kind && ordered[first].gate == ordered[end].gate)
            ++end;
        chooseTopoBoxes(graph, std::span(ordered).subspan(first, end - first), first, positions, owners,
                        unitCost, {}, schedule.capacityLimit(), boxes, activityChanges);
        first = end;
    }

    std::vector<NodeId> remap(schedule.nodes.size());
    schedule.nodes.clear();
    for (const auto& box : boxes) {
        auto node = std::move(ordered[box.first]);
        if (box.end > box.first + 1) {
            node.members.reserve(box.members);
            for (auto i = box.first + 1; i < box.end; ++i)
                node.members.insert(node.members.end(), ordered[i].members.begin(), ordered[i].members.end());
        }
        for (auto i = box.first; i < box.end; ++i)
            remap[schedule.compute[i]] = schedule.nodes.size();
        schedule.nodes.push_back(std::move(node));
    }
    for (auto& state : schedule.states) {
        const auto update = [&](std::vector<NodeId>& nodes) {
            for (auto& node : nodes)
                node = remap[node];
            std::ranges::sort(nodes);
            nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
        };
        update(state.readers);
        update(state.writers);
    }
    schedule.compute.resize(schedule.nodes.size());
    std::iota(schedule.compute.begin(), schedule.compute.end(), NodeId{0});
    StructurePhases{graph}.record("SemanticPacking", schedule);
}

void partitionGraph(const Graph& graph, Schedule& schedule, std::size_t threads, std::istream* profileInput,
                    const guide::Model& model, std::ostream* semanticOwnership, bool keepDeclared)
{
    const auto capacity = schedule.capacityLimit();
    const bool legacy = schedule.partitionMode == PartitionMode::Legacy;
    const bool exact = schedule.exactWakeSources;
    const auto& units = schedule.units;
    schedule.nodes.clear();
    schedule.semanticOwners.clear();
    schedule.compute.clear();
    schedule.mtasks.reset();
    schedule.states.clear();
    schedule.boundaries.clear();
    // A1 rewrites the graph before grouping. Repacking that graph retains its copy provenance.
    if (schedule.partitionMode != PartitionMode::EventTwoLayer) {
        schedule.copies.clear();
        schedule.epsilon = 0.0;
    }
    schedule.decodeFamilies.clear();
    schedule.duplicateMetrics.reset();
    schedule.structureCrossValuePacking.reset();
    auto& metrics = schedule.partitionMetrics;
    metrics = {.units = units.size()};
    StructurePhases phases(graph);
    if (schedule.partitionMode == PartitionMode::EventTwoLayer) {
        if (units.size() >= noUnit)
            throw std::invalid_argument("Too many stage-two partition units");
        const auto* guidePtr = model.sampleCount() ? &model : nullptr;
        partitionEventNodes(graph, schedule, threads, model.forStructuralPacking(), semanticOwnership, guidePtr);
        if (schedule.stateCut) {
            planStateWorkers(graph, schedule, guidePtr);
        } else {
            applySelectiveNba(graph, schedule, threads, guidePtr);
            planMTasks(graph, schedule, guidePtr);
        }
        if (!schedule.copies.empty()) {
            std::unordered_map<OperationId, Copy*, OperationIdHash> pending;
            for (auto& copy : schedule.copies)
                pending.emplace(copy.copy, &copy);
            for (NodeId id = 0; id < schedule.nodes.size(); ++id) {
                for (const auto op : schedule.nodes[id].members) {
                    if (const auto found = pending.find(op); found != pending.end())
                        found->second->destination = id;
                }
            }
        }
        phases.record("EventTwoLayer", schedule);
        return;
    }
    if (units.empty())
        return;
    if (units.size() >= noUnit)
        throw std::invalid_argument("Too many stage-two partition units");
    const auto operations = graph.operations();
    const auto maxOp = std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<uint32_t> positions(static_cast<std::size_t>(maxOp) + 1, noUnit);
    for (uint32_t i = 0; i < units.size(); ++i)
        positions[units[i].index] = i;
    if (schedule.partitionMode == PartitionMode::Semantic) {
        formSemanticNodes(graph, schedule, positions, schedule.cones.visible);
        phases.record("SemanticNodes", schedule);
        return;
    }
    std::shared_ptr<StructureCrossValuePacking> structurePacking;
    if (schedule.topoMinCut && crossValueStructureEnabled()) {
        structurePacking = std::make_shared<StructureCrossValuePacking>();
        structurePacking->operations.resize(positions.size());
    }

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
    std::optional<ExactWakeSources> sourceSets;
    std::vector<WakeSourceSetId> exactSources;
    std::vector<WakeSources> sources;
    if (exact) {
        sourceSets.emplace();
        exactSources.resize(units.size());
    } else {
        sources.resize(units.size());
    }
    simplify::parallelFor(units.size(), threads, [&](std::size_t i) {
        const auto operation = units[i];
        const auto& row = rows[i];
        if (row.kind != NodeKind::Combinational || row.external)
            return;
        const auto operands = graph.opOperands(operation);
        for (std::size_t j = 0; j < operands.size(); ++j)
            inputs[offsets[i] + j] = {positions[graph.valueDef(operands[j]).index], operands[j].index};
        if (!exact && isRead(graph.opKind(operation)))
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
        if (exact && row.kind == NodeKind::Combinational && isRead(graph.opKind(units[i])))
            sourceSets->add(exactSources[i], stateDeclaration(graph, units[i]).index, true);
        for (auto j = offsets[i]; j < offsets[i + 1]; ++j) {
            const auto [producer, value] = inputs[j];
            const bool pure = producer != noUnit && rows[producer].kind == NodeKind::Combinational &&
                              !rows[producer].external;
            if (exact) {
                if (pure)
                    sourceSets->include(exactSources[i], exactSources[producer]);
                else
                    sourceSets->add(exactSources[i], value, false);
            } else {
                if (pure)
                    includeSources(sources[i], sources[producer]);
                else
                    addSource(sources[i], value, false);
            }
        }
    }

    std::vector<uint32_t> ordered;
    ordered.reserve(units.size());
    for (uint32_t i = 0; i < units.size(); ++i)
        if (rows[i].kind == NodeKind::Combinational)
            ordered.push_back(i);
    const auto before = [&](uint32_t left, uint32_t right) {
        // Preserve the order of different fingerprints. A pure dependency
        // with matching fingerprints goes from a subset to a superset, so
        // cardinality orders strict inclusion within each fingerprint group.
        if (exact) {
            if (rows[left].component != rows[right].component)
                return rows[left].component < rows[right].component;
            const auto l = exactSources[left];
            const auto r = exactSources[right];
            if (l == r)
                return left < right;
            const auto order = sourceSets->orderingFingerprint(l) <=> sourceSets->orderingFingerprint(r);
            if (order != 0)
                return order < 0;
            return std::pair{sourceSets->get(l).size(), l} < std::pair{sourceSets->get(r).size(), r};
        }
        return std::tie(rows[left].component, sources[left], left) <
               std::tie(rows[right].component, sources[right], right);
    };
    std::ranges::sort(ordered, before);
    std::vector<std::size_t> weights;
    std::vector<WakeSources> nodeSources;
    std::vector<WakeSourceSetId> exactNodeSources;
    std::vector<uint32_t> nodeComponents;
    std::vector<uint8_t> movable;
    const auto registerNode = [&](NodeKind kind, Gate gate, uint32_t i) {
        const auto& row = rows[i];
        schedule.nodes.push_back({kind, std::move(gate), {}});
        weights.push_back(0);
        if (exact)
            exactNodeSources.push_back(exactSources[i]);
        else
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
        if (exact)
            sourceSets->include(exactNodeSources[left], exactNodeSources[right]);
        else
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
                    if (first == noUnit || before(i, first))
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
                                   rows[producer].external || before(producer, first);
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
        const auto readsLastNode = [&](uint32_t i) {
            // An eligible target contains only exact-source peers appended in
            // topological order. A dependency can only point into this unit.
            const auto& members = schedule.nodes.back().members;
            const auto operands = std::span(inputs).subspan(offsets[i], offsets[i + 1] - offsets[i]);
            return std::ranges::any_of(operands, [&](const Operand& operand) {
                return std::ranges::binary_search(members, operand.producer, {}, [&](OperationId member) {
                    return positions[member.index];
                });
            });
        };
        const Action sameSourceMerge{
            sameSourceAction,
            [&](const ActionContext& current, uint32_t i) {
                const auto& row = rows[i];
                return !current.partition.nodes.empty() && movable.back() && !row.external &&
                       nodeComponents.back() == row.component &&
                       (current.partition.unboundedSameSource || fits(weights.back(), row.weight)) &&
                       (exact ? exactNodeSources.back() == exactSources[i]
                                    && (!current.partition.sameSourceAdjacent || readsLastNode(i))
                              : sameSources(nodeSources.back(), sources[i]));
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
    const auto movablePrivateProducer = [&](OperationId operation, uint32_t source) {
        return movable[source] && graph.opKind(operation) != simplify::fixedPoint;
    };
    const auto effectIntervals = [&] {
        std::vector<uint32_t> intervals(units.size());
        uint32_t interval = 0;
        for (uint32_t i = 0; i < units.size(); ++i) {
            intervals[i] = interval;
            if (rows[i].kind != NodeKind::Combinational || rows[i].external)
                ++interval;
        }
        return intervals;
    };
    const auto uniqueConsumer = [&](OperationId operation, std::span<const uint32_t> owners,
                                    const simplify::LocalValueSet& visible) {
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

        std::vector<std::size_t> reserved;
        if (schedule.activityReservePrivate) {
            reserved.resize(combCount);
            const simplify::LocalValueSet visible(schedule.cones.visible.begin(), schedule.cones.visible.end());
            for (const auto i : ordered) {
                const auto source = initialOwners[i];
                if (!movablePrivateProducer(units[i], source))
                    continue;
                const auto destination = uniqueConsumer(units[i], initialOwners, visible);
                if (destination >= combCount || source == destination || !movable[destination] ||
                    !uniformNeed[destination] || nodeComponents[source] != nodeComponents[destination])
                    continue;
                // Count only producers that P-26 cannot itself internalize.
                const auto first = positions[schedule.nodes[destination].members.front().index];
                if (!uniformNeed[source] || !equalNeed(i, first)) {
                    auto& room = reserved[destination];
                    room += std::min<std::size_t>(rows[i].weight, capacity - room);
                }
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
        enum class Refusal { None, ProtectedOwner, MixedNeed, EffectInterval, Capacity, ReservedCapacity, AlternatePath };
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
            if (!reserved.empty() &&
                !fitsCapacity(capacity - weights[left] - weights[right], reserved[left], reserved[right]))
                return Refusal::ReservedCapacity;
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
                if (!reserved.empty())
                    reserved[left] += reserved[right];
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
            case Refusal::ReservedCapacity: ++activity.reservedCapacity; break;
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
    std::vector<uint32_t> inlineReaders;
    std::vector<std::size_t> capacityWeights;
    const auto privateProducers = [&](const Step& step) {
        owners.resize(units.size(), noUnit);
        for (uint32_t node = 0; node < schedule.nodes.size(); ++node)
            for (const auto member : schedule.nodes[node].members)
                owners[positions[member.index]] = node;
        const simplify::LocalValueSet visible(schedule.cones.visible.begin(), schedule.cones.visible.end());
        if (schedule.inlineCapacity || schedule.expressionCapacity) {
            auto protectedValues = simplify::externalPortValues(graph);
            protectedValues.insert(visible.begin(), visible.end());
            inlineReaders.resize(units.size(), noUnit);
            if (schedule.expressionCapacity) {
                const auto intervals = effectIntervals();
                std::vector<uint8_t> native(units.size());
                simplify::parallelFor(units.size(), threads, [&](std::size_t i) {
                    native[i] = owners[i] < movable.size() && movable[owners[i]] &&
                                nativeExpression(graph, units[i]);
                });
                simplify::parallelFor(units.size(), threads, [&](std::size_t i) {
                    if (!native[i])
                        return;
                    const auto reader = expressionReader(graph, units[i], positions, protectedValues, keepDeclared);
                    if (reader != noUnit && native[reader] && intervals[i] == intervals[reader])
                        inlineReaders[i] = reader;
                });
                metrics.expressionCandidates = std::ranges::count_if(inlineReaders, [](uint32_t reader) {
                    return reader != noUnit;
                });
            } else {
                // Local planning skips a whole node containing a fixed point.
                // Guard its effect component even if a later contraction can
                // bring the fixed point and an otherwise eligible pair together.
                std::vector<uint8_t> fixedPointComponents(component + 1);
                for (uint32_t i = 0; i < units.size(); ++i) {
                    if (graph.opKind(units[i]) == simplify::fixedPoint)
                        fixedPointComponents[rows[i].component] = 1;
                }
                simplify::parallelFor(units.size(), threads, [&](std::size_t i) {
                    if (rows[i].kind == NodeKind::Combinational && !rows[i].external &&
                        !fixedPointComponents[rows[i].component])
                        inlineReaders[i] = inlineReader(graph, units[i], positions, protectedValues, keepDeclared);
                });
            }
            capacityWeights = weights;
            for (uint32_t i = 0; i < units.size(); ++i) {
                const auto reader = inlineReaders[i];
                if (reader != noUnit && owners[i] == owners[reader] && movable[owners[i]])
                    --capacityWeights[owners[i]];
            }
        }
        const auto inlineInputs = [&](uint32_t unit, uint32_t owner) {
            std::size_t count = 0;
            for (auto j = offsets[unit]; j < offsets[unit + 1]; ++j) {
                const auto producer = inputs[j].producer;
                if (producer == noUnit || inlineReaders[producer] != unit || owners[producer] != owner)
                    continue;
                // Only copies can be read more than once by their sole reader.
                const auto earlier = std::span(inputs).subspan(offsets[unit], j - offsets[unit]);
                count += std::ranges::find(earlier, producer, &Operand::producer) == earlier.end();
            }
            return count;
        };
        const auto targetCapacity = [&](const PrivateProducer& candidate) {
            const auto [i, source, destination] = candidate;
            const auto reader = inlineReaders[i];
            return capacityWeights[destination] + rows[i].weight -
                   (reader != noUnit && owners[reader] == destination) - inlineInputs(i, destination);
        };
        using PrivateDecision = StructureCrossValuePacking::PrivateProducerDecision;
        const auto checkPrivateMove = [&](const ActionContext& current, const PrivateProducer& candidate) {
            const auto [i, source, destination] = candidate;
            if (destination == noUnit)
                return PrivateDecision::OtherUse;
            if (source == destination)
                return PrivateDecision::SameOwner;
            if (!movable[destination] || current.partition.nodes[destination].kind != NodeKind::Combinational)
                return PrivateDecision::DestinationProtected;
            if (nodeComponents[destination] != nodeComponents[source])
                return PrivateDecision::EffectInterval;
            if (inlineReaders.empty() ? !fits(weights[destination], rows[i].weight)
                                      : targetCapacity(candidate) > capacity)
                return PrivateDecision::Capacity;
            return PrivateDecision::Moved;
        };
        const Action privateProducerMerge{
            privateProducerAction,
            [&](const ActionContext& current, const PrivateProducer& candidate) {
                const auto decision = checkPrivateMove(current, candidate);
                if (structurePacking)
                    structurePacking->operations[units[candidate.unit].index].privateDecision = decision;
                return decision == PrivateDecision::Moved;
            },
            alwaysWorthwhile,
            [&](const PrivateProducer& candidate) {
                const auto [i, source, destination] = candidate;
                if (!inlineReaders.empty()) {
                    capacityWeights[destination] = targetCapacity(candidate);
                    const auto reader = inlineReaders[i];
                    capacityWeights[source] += inlineInputs(i, source) +
                        (reader != noUnit && owners[reader] == source);
                    capacityWeights[source] -= rows[i].weight;
                }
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
                if (movablePrivateProducer(operation, source)) {
                    consider({i, source, uniqueConsumer(operation, owners, visible)});
                } else if (structurePacking) {
                    structurePacking->operations[operation.index].privateDecision = PrivateDecision::SourceProtected;
                }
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
        if (rebuildSources) {
            if (exact)
                std::ranges::fill(exactNodeSources, WakeSourceSetId{0});
            else
                std::ranges::fill(nodeSources, WakeSources{});
        }
        for (uint32_t i = 0; i < units.size(); ++i) {
            const auto owner = owners[i];
            if (rows[i].kind != NodeKind::Combinational)
                continue;
            schedule.nodes[owner].members.push_back(units[i]);
            if (rebuildSources) {
                if (exact)
                    sourceSets->include(exactNodeSources[owner], exactSources[i]);
                else
                    includeSources(nodeSources[owner], sources[i]);
            }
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
    const auto mergedCapacity = [&](uint32_t left, uint32_t right) {
        auto weight = capacityWeights[left] + capacityWeights[right];
        // All edges go forward in the current topological order.
        for (const auto member : schedule.nodes[left].members) {
            const auto reader = inlineReaders[positions[member.index]];
            if (reader != noUnit && unions->find(owners[reader]) == right)
                --weight;
        }
        return weight;
    };
    const auto validCostPair = [&](uint32_t left, uint32_t right) {
        return movable[left] && movable[right] && nodeComponents[left] == nodeComponents[right] &&
               (inlineReaders.empty() ? fits(weights[left], weights[right])
                                      : mergedCapacity(left, right) <= capacity);
    };
    const auto profitable = [&](const ActionContext& current, const MergePair& candidate) {
        const auto [left, right] = candidate;
        if (legacy) {
            if (!exact && (saturatedSources(nodeSources[left]) || saturatedSources(nodeSources[right])))
                return false;
            return profitableLegacyMerge(graph, current.partition, schedule.nodes[left], schedule.nodes[right],
                [&]() -> std::tuple<long double, std::size_t, std::size_t> {
                    if (exact) {
                        const auto frequency = sourceSets->frequency(exactNodeSources[left], exactNodeSources[right]);
                        const auto combined = frequency.both + frequency.leftOnly + frequency.rightOnly;
                        const auto overlap = combined ? frequency.both / combined : 1.0L;
                        return {overlap, static_cast<std::size_t>(frequency.leftOnly),
                                static_cast<std::size_t>(frequency.rightOnly)};
                    }
                    const auto& leftSources = nodeSources[left];
                    const auto& rightSources = nodeSources[right];
                    return {schedule.fixedCost ? sourceOverlap(leftSources, rightSources) : 0.0L,
                            sourceWeight(leftSources, rightSources), sourceWeight(rightSources, leftSources)};
                }, weights[left], weights[right]);
        }
        const bool measured = profile && !profileNodes[left].empty() && !profileNodes[right].empty();
        if (!measured && !exact && (saturatedSources(nodeSources[left]) || saturatedSources(nodeSources[right])))
            return false;
        const auto frequency = measured ? profile->frequency(profileNodes[left], profileNodes[right])
                               : exact ? sourceSets->frequency(exactNodeSources[left], exactNodeSources[right])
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
                if (!inlineReaders.empty())
                    capacityWeights[left] = mergedCapacity(left, right);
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
                if (!inlineReaders.empty())
                    capacityWeights[left] = mergedCapacity(left, right);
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
    std::vector<uint8_t> topoMovable;
    const auto compactPartition = [&] {
        std::vector<Node> compacted;
        compacted.reserve(schedule.nodes.size());
        if (schedule.topoMinCut)
            topoMovable.reserve(topological.size());
        for (const auto node : topological) {
            if (!schedule.nodes[node].members.empty()) {
                if (schedule.topoMinCut)
                    topoMovable.push_back(movable[node]);
                compacted.push_back(std::move(schedule.nodes[node]));
            }
        }
        for (std::size_t i = combCount; i < schedule.nodes.size(); ++i)
            compacted.push_back(std::move(schedule.nodes[i]));
        schedule.nodes = std::move(compacted);
    };
    const auto topoMinCut = [&] {
        // The compact order contains the combinational DAG, followed by the
        // write and call nodes. Recover their boundaries from the unit order.
        const auto intervals = effectIntervals();
        for (uint32_t node = 0; node < schedule.nodes.size(); ++node)
            for (const auto member : schedule.nodes[node].members)
                owners[positions[member.index]] = node;

        std::vector<std::size_t> topoCapacity;
        std::vector<std::vector<uint32_t>> topoInlineReaders;
        if (!inlineReaders.empty()) {
            topoCapacity.resize(topoMovable.size());
            topoInlineReaders.resize(topoMovable.size());
            for (uint32_t node = 0; node < topoMovable.size(); ++node) {
                for (const auto member : schedule.nodes[node].members) {
                    const auto i = positions[member.index];
                    const auto reader = inlineReaders[i];
                    const auto target = reader == noUnit ? noUnit : owners[reader];
                    topoCapacity[node] += target != node;
                    if (target != noUnit && target != node)
                        topoInlineReaders[node].push_back(target);
                }
                std::ranges::sort(topoInlineReaders[node]);
            }
        }
        const auto packingWeight = [&](uint32_t node) {
            return topoCapacity.empty() ? schedule.nodes[node].members.size() : topoCapacity[node];
        };
        const auto runInterval = [&](uint32_t node) {
            const auto& members = schedule.nodes[node].members;
            if (!topoMovable[node] || packingWeight(node) > capacity)
                return noUnit;
            const auto first = intervals[positions[members.front().index]];
            return std::ranges::all_of(members, [&](OperationId op) {
                return intervals[positions[op.index]] == first;
            }) ? first : noUnit;
        };
        std::vector<TopoBox> boxes;
        if (structurePacking) {
            structurePacking->nodes.resize(topoMovable.size());
            std::size_t capacityThrough = 0;
            for (uint32_t node = 0; node < topoMovable.size(); ++node) {
                const auto& members = schedule.nodes[node].members;
                const auto& firstRow = rows[positions[members.front().index]];
                capacityThrough += packingWeight(node);
                auto& evidence = structurePacking->nodes[node];
                evidence.capacityThrough = capacityThrough;
                evidence.interval = intervals[positions[members.front().index]];
                using Protection = StructureCrossValuePacking::Protection;
                evidence.protection = Protection::None;
                if (!topoMovable[node]) {
                    if (schedule.nodes[node].decodeFamily)
                        evidence.protection = Protection::Decoder;
                    else if (firstRow.external)
                        evidence.protection = Protection::External;
                    else if (firstRow.weight > capacity)
                        evidence.protection = Protection::Weight;
                    else
                        evidence.protection = Protection::Other;
                }
                for (const auto member : members) {
                    const auto i = positions[member.index];
                    if (evidence.interval != intervals[i])
                        evidence.interval = StructureCrossValuePacking::missing;
                    auto& operation = structurePacking->operations[member.index];
                    operation.owner = node;
                    operation.generation = member.generation;
                    for (auto j = offsets[i]; j < offsets[i + 1]; ++j) {
                        const auto producer = inputs[j].producer;
                        if (producer == noUnit || owners[producer] >= node)
                            continue;
                        auto& next = structurePacking->nodes[owners[producer]].successors;
                        if (next.empty() || next.back() != node)
                            next.push_back(node);
                    }
                }
            }
        }
        for (uint32_t first = 0; first < topoMovable.size();) {
            const auto id = runInterval(first);
            auto end = first + 1;
            if (id != noUnit)
                while (end < topoMovable.size() && runInterval(end) == id)
                    ++end;
            if (structurePacking)
                for (auto node = first; node < end; ++node)
                    structurePacking->nodes[node].run = first;
            chooseTopoBoxes(graph, std::span(schedule.nodes).subspan(first, end - first), first,
                            positions, owners, topoCapacity, topoInlineReaders, capacity, boxes);
            first = end;
        }
        if (structurePacking) {
            structurePacking->inlineReaders = std::move(topoInlineReaders);
            for (const auto& box : boxes)
                for (auto node = box.first; node < box.end; ++node)
                    structurePacking->nodes[node].box = box.first;
            schedule.structureCrossValuePacking = std::move(structurePacking);
        }
        // Concatenating consecutive DAG nodes preserves producer-before-user
        // order within each box. Keep protected and effect nodes in place.
        std::vector<Node> packed;
        packed.reserve(boxes.size() + schedule.nodes.size() - topoMovable.size());
        for (const auto& box : boxes) {
            auto& node = schedule.nodes[box.first];
            if (box.end > box.first + 1) {
                node.members.reserve(box.members);
                for (auto i = box.first + 1; i < box.end; ++i) {
                    const auto& members = schedule.nodes[i].members;
                    node.members.insert(node.members.end(), members.begin(), members.end());
                }
            }
            packed.push_back(std::move(node));
        }
        for (std::size_t node = topoMovable.size(); node < schedule.nodes.size(); ++node)
            packed.push_back(std::move(schedule.nodes[node]));
        schedule.nodes = std::move(packed);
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
        case PartitionStep::TopoMinCut:
            if (!schedule.topoMinCut || !step.enables(topoMinCutAction))
                return;
            topoMinCut();
            break;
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
                const auto& fingerprint = exact ? sourceSets->orderingFingerprint(exactSources[position])
                                                : sources[position];
                return StructurePhases::InitialSource{rows[position].component, fingerprint};
            });
        }
        if (step.work == PartitionStep::InitialCombinational && exact && phases.hasInitialSingletonCensus()) {
            phases.recordInitialSingletons(schedule, ordered, weights, sourceSets->size(), [&](uint32_t i) {
                return StructurePhases::InitialUnit{rows[i].component, exactSources[i], rows[i].weight,
                                                    rows[i].external};
            }, [&](OperationId op) { return positions[op.index]; });
        }
    });
    if (schedule.expressionCapacity) {
        for (uint32_t node = 0; node < schedule.nodes.size(); ++node)
            for (const auto member : schedule.nodes[node].members)
                owners[positions[member.index]] = node;
        for (uint32_t i = 0; i < inlineReaders.size(); ++i) {
            const auto reader = inlineReaders[i];
            metrics.expressionCredits += reader != noUnit && owners[i] == owners[reader];
        }
    }
    if (exact)
        metrics.sourceBytes += exactSources.capacity() * sizeof(WakeSourceSetId) +
                               exactNodeSources.capacity() * sizeof(WakeSourceSetId) + sourceSets->bytes();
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
    if (schedule.cones.outputPhaseLocal) {
        for (const auto value : schedule.cones.outputPublications)
            flags[value.index] |= output;
    } else {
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
    }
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
