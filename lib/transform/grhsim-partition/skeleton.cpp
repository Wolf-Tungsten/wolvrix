#include "core/generation_options.hpp"
#include "transform/grhsim-partition/skeleton.hpp"

#include "../constant_index.hpp"
#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "shape-decisions.hpp"
#include "transform/grhsim-guide/calibration.hpp"
#include "transform/grhsim-partition/agenda.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "skeleton-decisions.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <functional>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {

using emit::ActivityPlan;
using emit::activityWordBits;
using emit::inlineActivityWords;

enum class SkeletonStep { PlanSkeleton, PlanTranslationUnits };

constexpr AgendaStep<SkeletonStep> skeletonAgenda[] = {
    {SkeletonStep::PlanSkeleton, {}, CandidateSelection::All, AgendaStop::AfterScan},
    {SkeletonStep::PlanTranslationUnits, {}, CandidateSelection::All, AgendaStop::AfterScan},
};

void planTableGroups(emit::Skeleton& model, std::size_t maxTuFunctions, std::size_t maxTuTableEntries)
{
    for (std::size_t first = 0; first < model.tables.size();) {
        std::size_t count = 0;
        std::size_t entries = 0;
        while (first + count < model.tables.size() && count < maxTuFunctions) {
            if (count && (model.tables[first].backdoorShard || model.tables[first + count].backdoorShard)) break;
            const auto next = model.tables[first + count].entries.size();
            if (next > maxTuTableEntries - entries) break;
            entries += next;
            ++count;
        }
        if (count == 0) throw std::logic_error("F54 table exceeds the translation-unit limit");
        model.tableGroups.push_back({first, count});
        first += count;
    }
}

std::size_t wideCompileWeight(std::string_view code)
{
    constexpr std::string_view prefix = "_BitInt(";
    std::size_t weight = 0;
    for (;;) {
        const auto pos = code.find(prefix);
        if (pos == code.npos) return weight;
        code.remove_prefix(pos + prefix.size());
        unsigned width = 0;
        const auto parsed = std::from_chars(code.data(), code.data() + code.size(), width);
        if (parsed.ec == std::errc{} && width >= 8192) weight += width / 2;
    }
}

void planFunctionGroups(emit::Skeleton& model, const SkeletonOptions& options, std::size_t coldBegin,
                        std::size_t threads)
{
    const auto sourceBudget = options.maxTuBytes;
    auto& functions = model.functions;
    struct Cost {
        std::size_t bytes;
        std::size_t extra;
    };
    std::vector<Cost> costs(functions.size());
    simplify::parallelFor(functions.size(), threads, [&](std::size_t i) {
        const auto& function = functions[i];
        std::size_t bytes = 128 + function.name.size() + function.parameters.size();
        std::size_t extra = 0;
        for (const auto& statement : function.statements) {
            bytes += statement.code.size() + 8;
            if (model.maxNativeWidth >= 8192) extra += wideCompileWeight(statement.code);
            if (options.dispatch == emit::ComputeDispatch::Straight)
                bytes += 4 * std::ranges::count(statement.code, '\n');
        }
        if (function.name.starts_with("grh_fixed_") || function.name.find("_segment_") != std::string::npos)
            extra += bytes;
        costs[i] = {bytes, extra};
    });
    for (std::size_t first = 0; first < functions.size();) {
        std::size_t count = 0;
        std::size_t bytes = 0;
        std::size_t weight = 0;
        while (first + count < functions.size() && count < options.maxTuFunctions) {
            const auto& function = functions[first + count];
            if (count && options.dispatch == emit::ComputeDispatch::GsimByte &&
                (first + count == coldBegin || function.name == "p_input" || function.name == "p_nba" ||
                 function.cacheGroup != functions[first].cacheGroup || function.cold != functions[first].cold))
                break;
            const auto [next, extra] = costs[first + count];
            if (count > 0 && bytes + next + extra > sourceBudget) break;
            bytes += next + extra;
            weight += extra;
            ++count;
        }
        if (first && functions[first - 1].cacheGroup != functions[first].cacheGroup)
            functions[first].pageAligned = true;
        model.functionGroups.push_back({first, count, weight});
        first += count;
    }
}

void planTranslationUnits(emit::Skeleton& model, const SkeletonOptions& options, std::size_t tableShardSize,
                          std::size_t threads)
{
    planTableGroups(model, options.maxTuFunctions, tableShardSize);
    const auto coldBegin = options.dispatch == emit::ComputeDispatch::GsimByte ?
        emit::skeleton_detail::orderByteFunctions(model, threads) : model.functions.size();
    planFunctionGroups(model, options, coldBegin, threads);
}

using ValueSet = std::unordered_set<core::ValueId, core::ValueIdHash>;
using OperationSet = std::unordered_set<core::OperationId, core::OperationIdHash>;

ValueSet activityReads(const core::Graph& graph, const partition::Node& node)
{
    ValueSet reads;
    for (const auto operation : node.members) {
        const auto operands = partition::activityOperands(graph, operation);
        reads.insert(operands.begin(), operands.end());
    }
    return reads;
}

bool observesEventPulses(const core::Graph& graph, const partition::Schedule& schedule,
                         const OperationSet& eventOperations)
{
    ValueSet pulseValues;
    for (const auto op : schedule.cones.event) {
        if (graph.opKind(op) != dialect::grhsim::op::edgeDetect &&
            std::ranges::none_of(graph.opOperands(op), [&](const auto value) {
                return pulseValues.contains(value);
            }))
            continue;
        for (const auto result : graph.opResults(op)) {
            pulseValues.insert(result);
            for (const auto use : graph.valueUsers(result)) {
                const auto kind = graph.opKind(use.operation);
                if (use.operandIndex == 0 && partition::isEvent(kind) && kind != dialect::grhsim::op::latchWritePort)
                    continue;
                if (eventOperations.contains(use.operation) && kind != dialect::grhsim::op::edgeDetect)
                    continue;
                return true;
            }
        }
    }
    for (const auto& port : graph.outputPorts())
        if (pulseValues.contains(port.value)) return true;
    for (const auto& port : graph.inoutPorts())
        if (pulseValues.contains(port.out) || pulseValues.contains(port.oe)) return true;
    return false;
}

bool observesEventPulseData(const core::Graph& graph, const partition::Schedule& schedule)
{
    ValueSet outputs;
    for (const auto& port : graph.outputPorts()) outputs.insert(port.value);
    for (const auto& port : graph.inoutPorts()) {
        outputs.insert(port.out);
        outputs.insert(port.oe);
    }

    ValueSet visited;
    std::vector<core::ValueId> pending;
    const auto visitResults = [&](core::OperationId operation) {
        for (const auto value : graph.opResults(operation))
            if (visited.insert(value).second) pending.push_back(value);
    };
    for (const auto operation : schedule.cones.event)
        if (graph.opKind(operation) == dialect::grhsim::op::edgeDetect)
            visitResults(operation);
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        if (outputs.contains(value)) return true;
        for (const auto use : graph.valueUsers(value)) {
            const auto kind = graph.opKind(use.operation);
            if (partition::isEvent(kind)) {
                if (use.operandIndex == 0 && kind != dialect::grhsim::op::latchWritePort) continue;
                return true;
            }
            if (kind == dialect::grhsim::op::edgeDetect ||
                core::operationEffect(graph, use.operation) == core::OpEffect::External)
                return true;
            visitResults(use.operation);
        }
    }
    return false;
}

std::uint64_t throughSlot(std::size_t word, std::size_t slot)
{
    if (slot == partition::noNode || word > slot / activityWordBits) return 0;
    if (word < slot / activityWordBits) return UINT64_MAX;
    return UINT64_MAX >> (activityWordBits - 1 - slot % activityWordBits);
}

std::vector<ActivityPlan::WordMask> wordMasks(const ActivityPlan& activity,
                                              std::span<const std::size_t> slots,
                                              std::size_t publisher)
{
    std::map<std::size_t, std::uint64_t> byWord;
    for (const auto slot : slots)
        byWord[slot / activityWordBits] |= std::uint64_t{1} << (slot % activityWordBits);
    std::vector<ActivityPlan::WordMask> result;
    result.reserve(byWord.size());
    for (const auto& [word, mask] : byWord)
        result.push_back({word, mask, publisher == noNode ? 0 : activity.againMask(word, mask, publisher)});
    return result;
}

void appendStateWordMasks(ActivityPlan& activity, std::size_t index, const partition::State& state)
{
    std::map<std::size_t, ActivityPlan::StateWordMask> byWord;
    for (const auto node : state.readers) {
        if (activity.stickyEnable.contains(node)) continue;
        const auto reader = activity.slots[node];
        auto& mask = byWord[reader / activityWordBits];
        mask.word = reader / activityWordBits;
        mask.readers |= std::uint64_t{1} << (reader % activityWordBits);
    }
    for (const auto node : state.writers) {
        const auto writer = activity.slots[node];
        auto& mask = byWord[writer / activityWordBits];
        mask.word = writer / activityWordBits;
        mask.writers |= std::uint64_t{1} << (writer % activityWordBits);
    }
    auto& row = activity.states[index];
    row = {activity.stateWords.size(), byWord.size()};
    if (row.count > inlineActivityWords) {
        row.tableBegin = activity.stateTableEntries;
        activity.stateTableEntries += 2 * row.count;
    }
    for (const auto& entry : byWord)
        activity.stateWords.push_back(entry.second);
}

// Only complete in-range coordinates prove disjointness. A dynamic address,
// whole-array read or row read observes all writes to the declaration.
std::optional<uint64_t> fixedLeaf(const core::Graph& graph, core::OperationId op, const core::LogicalType& type)
{
    const auto kind = graph.opKind(op);
    auto indices = graph.opOperands(op);
    if (kind == dialect::grhsim::op::registerWriteArrayPort ||
        kind == dialect::grhsim::op::registerWriteArrayMaskPort) {
        indices = indices.subspan(2, shape_detail::dataOperand(graph, op) - 2);
    } else if (kind != dialect::grh::op::registerReadArrayPort ||
               graph.valueWidth(graph.opResults(op).front()) > type.leafWidth()) {
        return std::nullopt;
    }
    if (indices.size() != type.shape.size())
        return std::nullopt;
    uint64_t offset = 0;
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto index = detail::boundedConstantIndex(graph, indices[axis]);
        if (!index || *index >= static_cast<uint64_t>(type.shape[axis]))
            return std::nullopt;
        offset = offset * type.shape[axis] + *index;
    }
    return offset;
}

void planLeafReaders(const core::Graph& graph, const Schedule& schedule, ActivityPlan& activity)
{
    struct Array {
        std::size_t state;
        core::LogicalType type;
        std::unordered_map<std::size_t, uint64_t> wildcard;
        std::unordered_map<uint64_t, std::unordered_map<std::size_t, uint64_t>> fixed;
        std::vector<std::pair<core::OperationId, uint64_t>> writes;
    };
    std::unordered_map<core::OperationId, Array, core::OperationIdHash> arrays;
    for (std::size_t i = 0; i < schedule.states.size(); ++i) {
        const auto& state = schedule.states[i];
        if (state.readers.empty() || state.writers.empty())
            continue;
        const auto type = dialect::grh::stateLogicalType(graph, state.declaration);
        if (!type.shape.empty())
            arrays.emplace(state.declaration, Array{i, type, {}, {}, {}});
    }
    if (arrays.empty())
        return;
    for (const auto node : schedule.compute) {
        const auto slot = activity.slots[node];
        for (const auto op : schedule.nodes[node].members) {
            const auto kind = graph.opKind(op);
            if (!isRead(kind) && !isWrite(kind))
                continue;
            const auto entry = arrays.find(stateDeclaration(graph, op));
            if (entry == arrays.end())
                continue;
            auto& array = entry->second;
            const auto leaf = fixedLeaf(graph, op, array.type);
            if (isRead(kind)) {
                if (activity.stickyEnable.contains(node)) continue;
                auto& targets = leaf ? array.fixed[*leaf] : array.wildcard;
                targets[slot / activityWordBits] |= uint64_t{1} << (slot % activityWordBits);
            } else if (leaf) {
                array.writes.emplace_back(op, *leaf);
            }
        }
    }
    for (const auto& [declaration, array] : arrays) {
        if (array.fixed.empty())
            continue;
        const auto all = activity.stateMasks(array.state);
        for (const auto& [op, leaf] : array.writes) {
            const auto match = array.fixed.find(leaf);
            std::vector<ActivityPlan::StateWordMask> filtered;
            for (auto word : all) {
                const auto dynamic = array.wildcard.find(word.word);
                word.readers = dynamic == array.wildcard.end() ? 0 : dynamic->second;
                if (match != array.fixed.end()) {
                    const auto same = match->second.find(word.word);
                    if (same != match->second.end())
                        word.readers |= same->second;
                }
                // Retain every competing writer. A writer can also read this
                // leaf, in which case stateMask must retain its reader bit.
                if (word.readers || word.writers)
                    filtered.push_back(word);
            }
            if (std::ranges::equal(filtered, all)) continue;
            if (filtered.size() > inlineActivityWords) {
                const auto targets = [](const auto& words) {
                    std::size_t n = 0;
                    for (const auto& word : words) n += std::popcount(word.readers | word.writers);
                    return n;
                };
                const auto before = targets(all);
                const auto after = targets(filtered);
                if (before - after < 4 && 4 * after > 3 * before) continue;
            }
            activity.leafReaders.emplace(op, std::move(filtered));
        }
    }
    // Only the target union goes in the table. Self reads and continuation
    // still use the individual write's reader and writer masks.
    std::map<std::vector<std::pair<std::size_t, uint64_t>>, std::size_t> offsets;
    for (const auto node : schedule.compute) {
        for (const auto op : schedule.nodes[node].members) {
            if (!isWrite(graph.opKind(op))) continue;
            const auto it = activity.leafReaders.find(op);
            if (it == activity.leafReaders.end() || it->second.size() <= inlineActivityWords) continue;
            std::vector<std::pair<std::size_t, uint64_t>> key;
            for (const auto& word : it->second) key.emplace_back(word.word, word.readers | word.writers);
            const auto [row, first] = offsets.try_emplace(std::move(key), activity.stateTableEntries);
            if (first) {
                activity.leafTables.push_back(op);
                activity.stateTableEntries += 2 * it->second.size();
            }
            activity.leafTableOffsets.emplace(op, row->second);
        }
    }
}

std::uint64_t lowMask(int width)
{
    return UINT64_MAX >> (64 - width);
}

std::uint64_t readerBits(const core::Graph& graph, core::OperationId op, core::ValueId value)
{
    namespace grh = dialect::grh;
    const auto width = graph.valueWidth(value);
    const auto args = graph.opOperands(op);
    if (graph.opKind(op) == grh::op::sliceStatic) {
        auto lo = core::readAttribute<int64_t>(graph, op, "sliceStart").value();
        const auto size = graph.valueWidth(graph.opResults(op).front());
        if (lo < 0 || size < 1 || lo > width - size) return UINT64_MAX;
        auto hi = lo + size - 1;
        if (width > 64) {
            lo /= 64;
            hi /= 64;
        }
        return lowMask(hi - lo + 1) << lo;
    }
    if (graph.opKind(op) == grh::op::bitAnd && args.size() == 2) {
        const auto other = args[args[0] == value ? 1 : 0];
        if (graph.valueWidth(other) == width)
            if (const auto mask = detail::constantIndex(graph, other))
                return width <= 64 ? *mask : std::uint64_t(*mask != 0);
    }
    return UINT64_MAX;
}

void planReaderBits(const core::Graph& graph, const Schedule& schedule, ActivityPlan& activity)
{
    using Uses = std::unordered_map<std::size_t, std::uint64_t>;
    std::unordered_map<core::ValueId, Uses, core::ValueIdHash> values;
    std::unordered_map<core::OperationId, Uses, core::OperationIdHash> states;
    ValueSet exposed;
    for (const auto& boundary : schedule.boundaries) exposed.insert(boundary.value);
    exposed.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
    exposed.insert(schedule.cones.outputPublications.begin(), schedule.cones.outputPublications.end());
    for (const auto node : schedule.compute) {
        if (activity.stickyEnable.contains(node)) continue;
        const auto slot = activity.slots[node];
        const auto& members = schedule.nodes[node].members;
        std::unordered_map<core::ValueId, std::uint64_t, core::ValueIdHash> used;
        for (const auto op : members) {
            for (const auto arg : activityOperands(graph, op)) {
                const auto width = graph.valueWidth(arg);
                if (width <= 1 || width > 4096) continue;
                used[arg] |= readerBits(graph, op, arg);
            }
        }
        for (const auto& [arg, mask] : used)
            if (mask != UINT64_MAX && exposed.contains(arg)) values[arg][slot] = mask;
        for (const auto op : members) {
            if (graph.opKind(op) != dialect::grh::op::registerReadPort) continue;
            const auto result = graph.opResults(op).front();
            if (graph.valueWidth(result) <= 1) continue;
            const auto it = used.find(result);
            // A published read must update the complete boundary even if
            // its local consumers only inspect a slice.
            states[stateDeclaration(graph, op)][slot] |= it == used.end() || exposed.contains(result)
                ? UINT64_MAX : it->second;
        }
    }
    const auto plan = [&](ActivityPlan::BitFilters& filters, std::size_t index, const auto& type,
                          const Uses& uses, const auto& words) {
        if (!type.shape.empty() || type.kind != core::ValueType::Logic || type.width <= 1 ||
            type.width > 4096 || type.domain != core::LogicDomain::TwoState || words.size() > inlineActivityWords)
            return;
        const auto full = lowMask(type.width > 64 ? (type.width + 63) / 64 : type.width);
        ActivityPlan::BitFilter filter{type.width > 64, {}};
        std::vector<std::uint64_t> masks;
        for (const auto& word : words) {
            std::map<std::uint64_t, std::uint64_t> groups;
            for (auto bits = word.mask; bits; bits &= bits - 1) {
                const auto bit = std::countr_zero(bits);
                const auto it = uses.find(word.word * activityWordBits + bit);
                if (it == uses.end() || (it->second & full) == full) continue;
                groups[it->second] |= std::uint64_t{1} << bit;
            }
            for (const auto& [mask, bits] : groups) {
                if (std::ranges::find(masks, mask) == masks.end()) masks.push_back(mask);
                if (masks.size() > 8) return;
                filter.groups.push_back({mask, word.word, bits});
            }
        }
        if (filter.groups.empty()) return;
        // Avoid an extra predicate for a lone partial reader mixed with
        // full-width consumers. A uniform slice replaces the old predicate.
        if (!filter.limbs) {
            unsigned partial = 0, targets = 0;
            for (const auto& group : filter.groups) partial += std::popcount(group.readers);
            for (const auto& word : words) targets += std::popcount(word.mask);
            if (partial != targets) return;
            if (masks.size() > 1 && partial < 4 && type.width > 8) return;
        }
        filters.emplace(index, std::move(filter));
    };
    for (std::size_t i = 0; i < schedule.boundaries.size(); ++i) {
        const auto& boundary = schedule.boundaries[i];
        if (boundary.producer == noNode) continue;
        const auto it = values.find(boundary.value);
        if (it != values.end())
            plan(activity.valueFilters, i, graph.valueLogicalType(boundary.value), it->second, activity.valueMasks(i));
    }
    for (std::size_t i = 0; i < schedule.states.size(); ++i) {
        const auto& state = schedule.states[i];
        if (state.writers.empty() || activity.states[i].tableBegin != noNode) continue;
        const auto it = states.find(state.declaration);
        if (it == states.end()) continue;
        std::vector<ActivityPlan::WordMask> words;
        for (const auto& raw : activity.stateMasks(i))
            words.push_back({raw.word, raw.readers & ~raw.writers});
        plan(activity.stateFilters, i, dialect::grh::stateLogicalType(graph, state.declaration), it->second, words);
    }
}

} // namespace

namespace skeleton_detail {

std::vector<BatchLevel> planBodyBatches(std::size_t statements, std::size_t maxOps)
{
    std::vector<BatchLevel> levels;
    auto limit = maxOps;
    while (statements > limit) {
        levels.push_back({statements, limit});
        statements = statements / limit + (statements % limit != 0);
        // With a one-op leaf budget the dispatcher still needs two children.
        limit = std::max<std::size_t>(2, maxOps);
    }
    return levels;
}

std::size_t activityTableShardSize(const SkeletonOptions& options)
{
    if (options.maxFunctionOps > std::numeric_limits<std::size_t>::max() / options.maxTuFunctions)
        throw std::invalid_argument("F54 translation-unit limits overflow");
    // Numeric initializer lists are cheap to compile compared with operation
    // bodies. Larger shards reduce both compiler starts and lookup metadata.
    return std::max<std::size_t>(1U << 20, options.maxFunctionOps * options.maxTuFunctions);
}

namespace {

ActivityTable planActivityTable(std::vector<std::size_t> entries, std::size_t shardSize)
{
    const auto lookup = entries.empty() ? ActivityTable::Lookup::Empty :
        entries.size() <= shardSize ? ActivityTable::Lookup::Direct : ActivityTable::Lookup::Sharded;
    return {std::move(entries), shardSize, lookup};
}

std::vector<std::size_t> flattenMasks(std::span<const ActivityPlan::WordMask> masks, bool backward)
{
    std::vector<std::size_t> entries;
    entries.reserve(masks.size() * (backward ? 3 : 2));
    for (const auto& mask : masks) {
        entries.push_back(mask.word);
        entries.push_back(static_cast<std::size_t>(mask.mask));
        if (backward) entries.push_back(static_cast<std::size_t>(mask.backward));
    }
    return entries;
}

ActivityTables::MaskRows planMaskRows(const std::vector<std::vector<std::size_t>>& rows,
                                      std::size_t shardSize)
{
    std::vector<std::size_t> offsets{0};
    std::vector<std::size_t> entries;
    offsets.reserve(rows.size() + 1);
    for (const auto& row : rows) {
        entries.insert(entries.end(), row.begin(), row.end());
        offsets.push_back(entries.size());
    }
    return {planActivityTable(std::move(offsets), shardSize), planActivityTable(std::move(entries), shardSize)};
}

} // namespace

ActivityTables planValueActivityTables(const ActivityPlan& activity, std::size_t shardSize)
{
    ActivityTables result;
    if (!activity.valueFallbacks.empty()) {
        std::vector<std::vector<std::size_t>> rows, backwardRows;
        rows.reserve(activity.valueFallbacks.size());
        bool hasBackward = false;
        for (const auto& row : activity.valueFallbacks) {
            hasBackward |= row.backward;
            if (!activity.hotPlan) {
                rows.push_back(row.backward ? std::vector<std::size_t>{} : flattenMasks(row.words, false));
                backwardRows.push_back(row.backward ? flattenMasks(row.words, true) : std::vector<std::size_t>{});
            } else {
                std::vector<ActivityPlan::WordMask> eff;
                eff.reserve(row.words.size());
                for (const auto& w : row.words) eff.push_back(activity.effectiveWordMask(w));
                rows.push_back(row.backward ? std::vector<std::size_t>{} : flattenMasks(eff, false));
                backwardRows.push_back(row.backward ? flattenMasks(eff, true) : std::vector<std::size_t>{});
            }
        }
        result.values = planMaskRows(rows, shardSize);
        if (hasBackward) result.backwardValues = planMaskRows(backwardRows, shardSize);
    }
    return result;
}

std::optional<ActivityTable> planStateActivityTable(const ActivityPlan& activity, std::size_t shardSize)
{
    std::vector<std::size_t> stateEntries;
    stateEntries.reserve(activity.stateTableEntries);
    const auto effectiveBits = [&](const ActivityPlan::StateWordMask& mask) -> std::size_t {
        if (!activity.hotPlan) return static_cast<std::size_t>(mask.readers | mask.writers);
        const auto effReaders = activity.effectiveWordMask({mask.word, mask.readers, 0}).mask;
        return static_cast<std::size_t>(effReaders | mask.writers);
    };
    for (std::size_t state = 0; state < activity.states.size(); ++state) {
        if (activity.states[state].tableBegin == noNode) continue;
        for (const auto& mask : activity.stateMasks(state)) {
            stateEntries.push_back(mask.word);
            stateEntries.push_back(effectiveBits(mask));
        }
    }
    for (const auto op : activity.leafTables) {
        for (const auto& mask : activity.leafReaders.at(op)) {
            stateEntries.push_back(mask.word);
            stateEntries.push_back(effectiveBits(mask));
        }
    }
    if (stateEntries.empty()) return std::nullopt;
    return planActivityTable(std::move(stateEntries), shardSize);
}

StateTableChange planStateTableChange(const ActivityPlan& activity, std::size_t state,
                                     std::size_t writerSlot, core::OperationId write)
{
    const auto begin = write ? activity.leafTableOffsets.at(write) : activity.states.at(state).tableBegin;
    const auto writerWord = writerSlot == noNode ? noNode : writerSlot / activityWordBits;
    const auto masks = activity.stateMasks(state, write);
    StateTableChange result{UINT64_MAX, 0, std::nullopt};
    const auto writer = std::ranges::lower_bound(masks, writerWord, {}, &ActivityPlan::StateWordMask::word);
    const auto inWriterWord = writer != masks.end() && writer->word == writerWord;
    if (inWriterWord) {
        // Writers can also read their own state. Keep that reader bit.
        result.keepMask = ~(std::uint64_t{1} << (writerSlot % activityWordBits)) | writer->readers;
        result.backwardMask = activity.stateMask(*writer, writerSlot).backward;
    }
    if (activity.eventTwoLayer) {
        auto end = writer + (inWriterWord && result.backwardMask != 0);
        while (end != masks.begin() && !activity.stateMask(*std::prev(end), writerSlot).backward)
            --end;
        if (end != masks.begin())
            result.backwardEnd = begin + 2 * (end - masks.begin());
    } else if (activity.preciseRoundContinuation && writerSlot != noNode &&
        (writer != masks.begin() || result.backwardMask != 0))
        result.backwardEnd = begin + 2 * ((writer - masks.begin()) + (result.backwardMask != 0));
    return result;
}

ComputeWord planComputeWord(const emit::Shape& shape, std::span<const NodeId> nodes,
                            const SkeletonOptions& options)
{
    ComputeWord word;
    for (std::size_t bit = 0; bit < nodes.size(); ++bit)
        word.masks[shape.nodeGates.at(nodes[bit])] |= std::uint64_t{1} << bit;
    if (options.dispatch != emit::ComputeDispatch::Switch)
        word.scan = ComputeWord::Scan::Straight;
    else if (shape.activity.activityWordRegisters)
        word.scan = ComputeWord::Scan::LocalSwitch;
    else
        word.scan = ComputeWord::Scan::LegacySwitch;
    word.gated = word.scan != ComputeWord::Scan::LocalSwitch ||
        nodes.size() != activityWordBits || word.masks.size() != 1 || !word.masks.contains("true");
    word.inlineLimits = options.inlineLimits &&
        (word.scan == ComputeWord::Scan::LocalSwitch || !options.dynamicCounts);
    return word;
}

bool isSmallComputeNode(const emit::Shape& shape, NodeId node, bool limitInlineBytes)
{
    return shape.nodeSegments.at(node).ends.empty() && shape.nodeDispatchStatements.at(node) <= 8 &&
        (limitInlineBytes || std::ranges::none_of(shape.nodes.at(node), [](const emit::Statement& statement) {
            return !statement.additionalOperations.empty();
        }));
}

bool InlineBudget::fits(std::span<const emit::ModelStatement> body)
{
    if (!enabled_) return true;
    constexpr std::size_t maxInlineBytes = 4 * 1024;
    constexpr std::size_t maxWordInlineBytes = 96 * 1024;
    const auto bytes = std::accumulate(body.begin(), body.end(), std::size_t{},
        [](std::size_t size, const emit::ModelStatement& statement) { return size + statement.code.size(); });
    if (bytes > maxInlineBytes || bytes_ + bytes > maxWordInlineBytes) return false;
    bytes_ += bytes;
    return true;
}

LocalComputeBody planLocalComputeBody(const emit::Shape& shape, NodeId node, bool small,
                                      std::span<const emit::ModelStatement> body, InlineBudget& budget)
{
    const bool sharedActivity = shape.nodeUsesActivityTables.at(node) != 0;
    return {small && budget.fits(body), sharedActivity};
}

std::size_t straightGroupEnd(std::size_t begin, std::size_t nodes)
{
    // Keep an eight-slot guard before scanning the individual bits.
    constexpr std::size_t groupBits = 8;
    return std::min(nodes, begin + groupBits);
}

bool planStraightBit(StraightGroup& group, const emit::Shape& shape, NodeId node, std::size_t bit)
{
    const bool gated = shape.nodeGates.at(node) != "true";
    group.mask |= std::uint64_t{1} << bit;
    group.gated |= gated;
    return gated;
}

bool fitsStraightInline(std::size_t bodyBytes)
{
    constexpr std::size_t maxInlineBytes = 2 * 1024;
    return bodyBytes <= maxInlineBytes;
}

void planStraightGroup(std::vector<StraightPart>& parts, std::uint64_t mask, std::size_t groupBytes)
{
    constexpr std::size_t maxPartBytes = 24 * 1024;
    if (parts.back().bytes + groupBytes > maxPartBytes && parts.back().mask != 0)
        parts.push_back({parts.back().end, 0, 0});
    auto& part = parts.back();
    ++part.end;
    part.mask |= mask;
    part.bytes += groupBytes;
}

} // namespace skeleton_detail

ActivityPlan buildActivityPlan(const core::Graph& graph, const partition::Schedule& schedule,
                               std::size_t threads, bool preciseRoundContinuation,
                               ActivityPlan::StickyEnables stickyEnable)
{
    ActivityPlan activity;
    activity.stickyEnable = std::move(stickyEnable);
    activity.eventTwoLayer = schedule.partitionMode == PartitionMode::EventTwoLayer;
    activity.preciseRoundContinuation = preciseRoundContinuation || activity.eventTwoLayer;
    activity.slots.resize(schedule.nodes.size());
    for (std::size_t i = 0; i < schedule.compute.size(); ++i)
        activity.slots[schedule.compute[i]] = i;
    if (activity.eventTwoLayer) {
        activity.topWordMask.resize(schedule.compute.size() / activityWordBits +
                                    (schedule.compute.size() % activityWordBits != 0));
        for (const auto node : schedule.compute) {
            if (schedule.nodes[node].snEvent.value().kind != EventKind::Top) continue;
            const auto slot = activity.slots[node];
            activity.topWordMask[slot / activityWordBits] |= std::uint64_t{1} << (slot % activityWordBits);
        }
        ValueSet eventOperands;
        for (const auto op : schedule.cones.event)
            eventOperands.insert(graph.opOperands(op).begin(), graph.opOperands(op).end());
        for (const auto& port : graph.inputPorts())
            if (eventOperands.contains(port.value)) activity.eventInputs.insert(port.value);
        for (const auto& port : graph.inoutPorts())
            if (eventOperands.contains(port.in)) activity.eventInputs.insert(port.in);
    }
    std::vector<ValueSet> reads(schedule.nodes.size());
    simplify::parallelFor(schedule.nodes.size(), threads, [&](std::size_t node) {
        if (const auto it = activity.stickyEnable.find(node); it != activity.stickyEnable.end()) {
            for (const auto index : it->second)
                reads[node].insert(schedule.boundaries[index].value);
        } else {
            reads[node] = activityReads(graph, schedule.nodes[node]);
        }
    });
    const OperationSet eventOperations(schedule.cones.event.begin(), schedule.cones.event.end());
    // A pulse flowing through unused data or only into a fire operand is not observable.
    activity.observableEventPulses = activity.eventTwoLayer ? observesEventPulseData(graph, schedule) :
        preciseRoundContinuation && observesEventPulses(graph, schedule, eventOperations);
    activity.values.resize(schedule.boundaries.size());
    simplify::parallelFor(schedule.boundaries.size(), threads, [&](std::size_t i) {
        const auto& boundary = schedule.boundaries[i];
        auto& value = activity.values[i];
        value.eventResample = activity.preciseRoundContinuation &&
            boundary.producer != partition::noNode && boundary.event &&
            !eventOperations.contains(graph.valueDef(boundary.value)) &&
            (activity.eventTwoLayer || !activity.observableEventPulses);
        if (boundary.consumers.empty())
            return;
        const auto publisher = !activity.preciseRoundContinuation || boundary.producer == partition::noNode ? partition::noNode :
                               activity.slots[boundary.producer];
        value.readsProducer = !activity.eventTwoLayer && boundary.producer != partition::noNode &&
            std::ranges::find(boundary.consumers, boundary.producer) != boundary.consumers.end();
        const auto readsValue = [&](std::size_t node) {
            return (!activity.eventTwoLayer || node != boundary.producer) && reads[node].contains(boundary.value);
        };
        if (boundary.consumers.size() == 1) {
            const auto node = boundary.consumers.front();
            if (readsValue(node)) {
                const auto slot = activity.slots[node];
                const auto bit = std::uint64_t{1} << (slot % activityWordBits);
                const auto word = slot / activityWordBits;
                value.words.push_back({word, bit,
                    publisher == noNode ? 0 : activity.againMask(word, bit, publisher)});
            }
            return;
        }
        std::vector<std::size_t> targets;
        for (const auto node : boundary.consumers)
            if (readsValue(node)) targets.push_back(activity.slots[node]);
        value.words = wordMasks(activity, targets, publisher);
    });
    // Assign identical rows the same index in boundary order. Keep only the
    // indexes in the interning map so it does not duplicate the mask storage.
    std::unordered_multimap<std::size_t, std::size_t> rowIndexes;
    for (auto& value : activity.values) {
        if (value.words.size() > inlineActivityWords) {
            auto words = std::move(value.words);
            std::size_t hash = 0;
            for (const auto& word : words) {
                hash = std::rotl(hash, 7) ^ std::hash<std::size_t>{}(word.word);
                hash = std::rotl(hash, 7) ^ std::hash<std::uint64_t>{}(word.mask);
                hash = std::rotl(hash, 7) ^ std::hash<std::uint64_t>{}(word.backward);
            }
            const auto [begin, end] = rowIndexes.equal_range(hash);
            for (auto entry = begin; entry != end; ++entry) {
                if (activity.valueFallbacks[entry->second].words == words) {
                    value.fallback = entry->second;
                    break;
                }
            }
            if (value.fallback == partition::noNode) {
                value.fallback = activity.valueFallbacks.size();
                rowIndexes.emplace(hash, value.fallback);
                const auto backward = std::ranges::any_of(words, [](const auto& word) { return word.backward != 0; });
                activity.valueFallbacks.push_back({std::move(words), backward});
            }
        }
    }
    activity.states.resize(schedule.states.size());
    for (std::size_t i = 0; i < schedule.states.size(); ++i)
        appendStateWordMasks(activity, i, schedule.states[i]);
    if (activity.eventTwoLayer) {
        planLeafReaders(graph, schedule, activity);
        planReaderBits(graph, schedule, activity);
    }
    if (!activity.preciseRoundContinuation) return activity;
    std::unordered_set<core::OperationId, core::OperationIdHash> eventStates;
    for (const auto operation : schedule.cones.event)
        if (partition::isRead(graph.opKind(operation)))
            eventStates.insert(partition::stateDeclaration(graph, operation));
    for (std::size_t i = 0; i < schedule.states.size(); ++i)
        activity.states[i].eventResample = eventStates.contains(schedule.states[i].declaration);

    activity.publications = emit::skeleton_detail::countPublications(graph, schedule, activity);
    return activity;
}

emit::Skeleton planSkeleton(const core::Graph& graph, const Schedule& schedule,
                            emit::Shape&& shape, const SkeletonOptions& options, std::size_t threads)
{
    if (options.maxFunctionOps == 0 || options.maxTuFunctions == 0 || options.maxTuBytes == 0 ||
        options.maxEvalRounds == 0 || options.maxFixedPointRounds == 0 ||
        options.gsimByteNodeBudget == 0 || options.gsimByteBatchBudget == 0)
        throw std::invalid_argument("F54 skeleton options must be positive");
    if (shape.activity.dynamicCounts != options.dynamicCounts)
        throw std::invalid_argument("F54 shape and skeleton dynamic counting options must agree");
    if (shape.activity.gsimByteDispatch != (options.dispatch == emit::ComputeDispatch::GsimByte))
        throw std::invalid_argument("Shape and skeleton must both select gsim-byte dispatch");
    if (shape.activity.activityWordRegisters != (options.activityWordRegisters && !options.dynamicCounts &&
                                                !shape.activity.gsimByteDispatch) ||
        shape.activity.perfCounters != (!options.elidePerfCounters || options.dynamicCounts))
        throw std::invalid_argument("F54 shape and skeleton activity word and performance counter options must agree");

    emit::Skeleton skeleton;
    std::size_t tableShardSize = 0;
    runAgenda(std::span<const AgendaStep<SkeletonStep>>{skeletonAgenda}, [&](const auto& step) {
        switch (step.work) {
        case SkeletonStep::PlanSkeleton: {
            namespace render = emit::skeleton_detail;
            skeleton = render::makeSkeleton(graph, schedule, shape, options, threads);
            skeleton.parallelNba = !schedule.stateCut && skeleton.simThreads > 1 && shape.activity.eventTwoLayer &&
                shape.activity.parallel && !options.dynamicCounts && !shape.activity.perfCounters &&
                !skeleton.sampleState &&
                std::ranges::count_if(shape.nba, [](const auto& row) { return !row.empty(); }) >=
                    static_cast<std::ptrdiff_t>(16 * skeleton.simThreads) &&
                std::ranges::all_of(schedule.states, [&](const auto& state) {
                    return state.nba.empty() || graph.opKind(state.declaration) == dialect::grh::op::registerDecl;
                });
            render::addPublicApi(skeleton, shape, options);
            tableShardSize = skeleton_detail::activityTableShardSize(options);
            render::addActivity(skeleton, shape.activity, options, tableShardSize);
            render::addInput(skeleton, shape, options.maxFunctionOps);
            render::addEvent(skeleton, shape, options.maxFunctionOps);
            render::addCompute(skeleton, graph, schedule, shape, options, threads);
            render::addNba(skeleton, shape, options, threads);
            render::addOutput(skeleton, shape, options.maxFunctionOps);
            render::addFixedPoints(skeleton, shape, options, threads);
            render::addSampling(skeleton, shape, options);
            if (!options.dynamicCounts && !skeleton.provenanceGraph)
                progsynth::optimizeNodeFunctions(skeleton.functions, shape.bytePools, threads);
            if (const char* calMapPath = core::generationOption("emit-cal-map"); calMapPath && *calMapPath) {
                guide::CalMapData cal;
                const bool hier = schedule.stateCut && schedule.stateCut->hierarchical;
                const auto physCcds = static_cast<std::uint32_t>(std::max<std::size_t>(1, schedule.cacheGroups));
                const auto physL = static_cast<std::uint32_t>(
                    std::max<std::size_t>(1, schedule.simThreads / physCcds));
                cal.header.physicalCcds = hier ? schedule.stateCut->physicalCcdCount() : physCcds;
                cal.header.lanesPerPhysicalCcd = hier ? schedule.stateCut->lanesPerPhysicalCcd() : physL;
                cal.header.islands = hier ? schedule.stateCut->islandCount : 1U;
                cal.header.lanesPerIsland = hier ? schedule.stateCut->lanesPerIsland
                                                 : static_cast<std::uint32_t>(schedule.simThreads);
                std::uint64_t schedFp = UINT64_C(14695981039346656037);
                const auto mixFp = [&](std::uint64_t v) {
                    schedFp ^= v;
                    schedFp *= UINT64_C(1099511628211);
                };
                mixFp(schedule.simThreads);
                mixFp(cal.header.islands);
                mixFp(cal.header.lanesPerIsland);
                mixFp(schedule.compute.size());
                std::unordered_map<std::uint64_t, std::uint32_t> regionIdxByKey;
                const auto internRegion = [&](std::string_view sym) -> std::uint32_t {
                    auto name = guide::extractStableRegionName(sym, 4U);
                    const auto key = guide::computeStableRegionKey(sym, 4U);
                    auto [it, inserted] = regionIdxByKey.try_emplace(key, static_cast<std::uint32_t>(cal.regions.size()));
                    if (inserted) {
                        const auto parentKey = guide::computeStableRegionKey(sym, 3U);
                        cal.regions.push_back({key, parentKey, std::move(name)});
                    }
                    return it->second;
                };
                // P8D-7c: Map nodes to real semantic state declaration symbols (never raw tmp_op_*).
                std::vector<std::uint32_t> nodePrimaryState(schedule.nodes.size(), UINT32_MAX);
                std::vector<std::string> stateDeclSyms(schedule.states.size());
                for (std::size_t si = 0; si < schedule.states.size(); ++si) {
                    const auto& st = schedule.states[si];
                    stateDeclSyms[si] = graph.operationDisplayName(st.declaration);
                    for (auto n : st.writers)
                        if (n < nodePrimaryState.size() && nodePrimaryState[n] == UINT32_MAX)
                            nodePrimaryState[n] = static_cast<std::uint32_t>(si);
                    for (auto n : st.readers)
                        if (n < nodePrimaryState.size() && nodePrimaryState[n] == UINT32_MAX)
                            nodePrimaryState[n] = static_cast<std::uint32_t>(si);
                }
                const auto isSyntheticName = [](std::string_view s) {
                    return s.empty() || s.starts_with("tmp_op_") || s.starts_with("tmp_") || s.starts_with("_tmp");
                };
                const auto resolveSemanticSym = [&](core::OperationId op, std::size_t nodeId,
                                                    std::uint32_t& outStateOrd) -> std::string {
                    outStateOrd = (nodeId < nodePrimaryState.size() && nodePrimaryState[nodeId] != UINT32_MAX)
                        ? nodePrimaryState[nodeId] : 0U;
                    if (const auto regDecl = graph.referencedOperation(op, "regSymbol")) {
                        auto s = graph.operationDisplayName(regDecl);
                        if (!isSyntheticName(s)) return s;
                    }
                    if (const auto memDecl = graph.referencedOperation(op, "memSymbol")) {
                        auto s = graph.operationDisplayName(memDecl);
                        if (!isSyntheticName(s)) return s;
                    }
                    for (const auto res : graph.opResults(op)) {
                        auto vn = graph.valueDisplayName(res);
                        if (!isSyntheticName(vn)) return vn;
                    }
                    auto opName = graph.operationDisplayName(op);
                    if (!isSyntheticName(opName)) return opName;
                    if (nodeId < nodePrimaryState.size() && nodePrimaryState[nodeId] != UINT32_MAX)
                        return stateDeclSyms[nodePrimaryState[nodeId]];
                    return opName;
                };
                const auto estimateOpTicks = [&](core::OperationId op) -> float {
                    std::size_t maxW = 1;
                    for (const auto res : graph.opResults(op))
                        maxW = std::max<std::size_t>(maxW, static_cast<std::size_t>(std::max<std::int32_t>(1, graph.valueWidth(res))));
                    const float limbs = static_cast<float>((maxW + 63) / 64);
                    const auto k = graph.opKind(op);
                    if (k == dialect::grh::op::mul || k == dialect::grh::op::div || k == dialect::grh::op::mod)
                        return 4.0f * limbs;
                    if (k == dialect::grh::op::registerReadPort || k == dialect::grh::op::registerWritePort ||
                        k == dialect::grh::op::latchReadPort || k == dialect::grh::op::latchWritePort)
                        return 2.0f * limbs;
                    if (k == dialect::grh::op::mux || k == dialect::grh::op::concat)
                        return 1.5f * limbs;
                    return 1.0f * limbs;
                };
                if (schedule.mtasks) {
                    const auto& tasks = schedule.mtasks->tasks;
                    cal.tasks.reserve(tasks.size());
                    for (const auto& task : tasks) {
                        guide::CalTaskRow row{};
                        row.task = static_cast<std::uint32_t>(task.id);
                        row.island = hier ? task.homeIsland : 0U;
                        row.physicalCcd = hier ? schedule.stateCut->physicalCcdOfLane(task.thread)
                                               : static_cast<std::uint32_t>(task.thread / physL);
                        row.homeLane = task.thread;
                        row.fixedHome = task.fixedWorker ? 1U : 0U;
                        row.entryBegin = static_cast<std::uint32_t>(cal.regionEntries.size());
                        mixFp((static_cast<std::uint64_t>(row.island) << 32) | row.task);
                        mixFp(row.homeLane);
                        struct RegAgg { float activeTicks = 0.0f; float expTicks = 0.0f; std::uint32_t stateOrd = 0; };
                        std::unordered_map<std::uint32_t, RegAgg> regAgg;
                        for (std::size_t s = task.slotBegin; s < task.slotBegin + task.slotCount; ++s) {
                            const auto nodeId = schedule.compute[s];
                            const auto& members = schedule.nodes[nodeId].members;
                            for (const auto op : members) {
                                std::uint32_t stOrd = 0;
                                const auto sym = resolveSemanticSym(op, nodeId, stOrd);
                                const auto rIdx = internRegion(sym);
                                const float tk = estimateOpTicks(op);
                                auto& agg = regAgg[rIdx];
                                agg.activeTicks += tk;
                                agg.expTicks += tk;
                                if (agg.stateOrd == 0 && stOrd != 0) agg.stateOrd = stOrd;
                            }
                        }
                        for (const auto& [rIdx, agg] : regAgg) {
                            cal.regionEntries.push_back({rIdx, agg.stateOrd, agg.activeTicks, agg.expTicks});
                        }
                        row.entryCount = static_cast<std::uint32_t>(cal.regionEntries.size()) - row.entryBegin;
                        row.featureBegin = static_cast<std::uint32_t>(cal.featureEntries.size());
                        cal.featureEntries.push_back({
                            guide::CalFeatureKind::DispatchChecks, 0U, row.task,
                            static_cast<float>(task.slotCount), static_cast<float>(task.slotCount) * 2.5f
                        });
                        row.featureCount = static_cast<std::uint32_t>(cal.featureEntries.size()) - row.featureBegin;
                        cal.tasks.push_back(row);
                    }
                }
                cal.header.taskCount = static_cast<std::uint32_t>(cal.tasks.size());
                cal.header.regionCount = static_cast<std::uint32_t>(cal.regions.size());
                cal.header.entryCount = static_cast<std::uint32_t>(cal.regionEntries.size());
                cal.header.featureCount = static_cast<std::uint32_t>(cal.featureEntries.size());
                cal.header.scheduleFingerprint = schedFp;
                (void)guide::writeCalMap01(calMapPath, cal);
            }
            if (!shape.decodeDictDefinitions.empty() && !skeleton.functions.empty()) {
                auto* target = &skeleton.functions.front();
                for (auto& fn : skeleton.functions) {
                    if (!fn.isPublic) {
                        target = &fn;
                        break;
                    }
                }
                if (!target->tableDefinition.empty()) target->tableDefinition += "\n";
                target->tableDefinition += shape.decodeDictDefinitions;
            }
            if (skeleton.waveform)
                skeleton.privateMembers.emplace_back("std::unique_ptr<grh_runtime::Waveform> grh_waveform_{};");
            break;
        }
        case SkeletonStep::PlanTranslationUnits:
            planTranslationUnits(skeleton, options, tableShardSize, threads);
            break;
        }
    });
    return skeleton;
}

} // namespace wolvrix::lib::transform::partition

namespace wolvrix::lib::transform::emit {

std::uint64_t ActivityPlan::againMask(std::size_t word, std::uint64_t mask, std::size_t publisher) const
{
    if (!eventTwoLayer) return mask & partition::throughSlot(word, publisher);
    const auto scanned = publisher == partition::noNode ? UINT64_MAX : partition::throughSlot(word, publisher);
    return mask & topWordMask.at(word) & scanned;
}

ActivityPlan::WordMask ActivityPlan::effectiveWordMask(WordMask raw) const
{
    if (!hotPlan || !raw.mask) return raw;
    const auto& hp = *hotPlan;
    const auto baseSlot = raw.word * activityWordBits;
    std::uint64_t mask = raw.mask;
    std::uint64_t backward = raw.backward;
    if (!hp.guardLeaderSlot.empty()) {
        std::uint64_t remapped = 0;
        std::uint64_t remappedBack = 0;
        for (auto bits = mask; bits; bits &= bits - 1) {
            const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
            const auto slot = baseSlot + bit;
            const auto leader = slot < hp.guardLeaderSlot.size() ? hp.guardLeaderSlot[slot] : partition::noNode;
            const auto dstBit = leader != partition::noNode ? (leader % activityWordBits) : bit;
            const auto dstMask = std::uint64_t{1} << dstBit;
            remapped |= dstMask;
            if ((backward >> bit) & 1U) remappedBack |= dstMask;
        }
        mask = remapped;
        backward = remappedBack;
    }
    if (raw.word < hp.deadWordMask.size()) {
        const auto dead = hp.deadWordMask[raw.word];
        mask &= ~dead;
        backward &= ~dead;
    }
    return {raw.word, mask, backward};
}

bool ActivityPlan::fallbackHasLiveConsumers(std::size_t row) const
{
    if (row >= valueFallbacks.size()) return false;
    if (!hotPlan) return !valueFallbacks[row].words.empty();
    for (const auto& w : valueFallbacks[row].words) {
        if (effectiveWordMask(w).mask != 0) return true;
    }
    return false;
}

bool ActivityPlan::valueNeedsActivity(std::size_t boundary) const
{
    const auto& row = values.at(boundary);
    if (row.fallback != partition::noNode) return fallbackHasLiveConsumers(row.fallback);
    if (!hotPlan) return !row.words.empty();
    for (const auto& w : row.words) {
        if (effectiveWordMask(w).mask != 0) return true;
    }
    return false;
}

ActivityPlan::WordMask ActivityPlan::stateMask(const StateWordMask& word, std::size_t writerSlot) const
{
    auto writers = word.writers;
    if (writerSlot != partition::noNode && word.word == writerSlot / activityWordBits)
        writers &= ~(std::uint64_t{1} << (writerSlot % activityWordBits));
    const auto readers = hotPlan ? effectiveWordMask({word.word, word.readers, 0}).mask : word.readers;
    const auto mask = readers | writers;
    return {word.word, mask, againMask(word.word, mask, writerSlot)};
}

} // namespace wolvrix::lib::transform::emit
