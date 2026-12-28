#include "core/generation_options.hpp"
#include "transform/grhsim-partition/local.hpp"
#include "transform/grhsim-progsynth/local-synth.hpp"
#include "transform/grhsim-progsynth/masked-pop-matrix.hpp"
#include "transform/grhsim-progsynth/segment-tile.hpp"

#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-partition/agenda.hpp"

#include "../grhsim-simplify/local-rules.hpp"
#include "local-internal.hpp"
#include "shape-decisions.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace wolvrix::lib::transform::partition {
namespace {

using namespace core;
using simplify::localOperands;
using simplify::nativeScalar;
using simplify::removableLocally;
using simplify::saveLocalExpression;
using simplify::scalarLogic;
using ValueSet = simplify::LocalValueSet;
namespace op = dialect::grh::op;

enum class LocalStep { SimplifyAndPlanReadsWrites };

constexpr std::string_view reuseStateReadAction = "reuseStateRead";
constexpr std::string_view planElementReadAction = "planElementRead";
constexpr std::string_view planRowReadsAction = "planRowReads";
constexpr std::string_view planAggregateWriteAction = "planAggregateWrite";
constexpr std::string_view planCachesAction = "planCaches";

constexpr std::string_view localActions[] = {
    reuseStateReadAction, planElementReadAction, planRowReadsAction, planAggregateWriteAction, planCachesAction,
};

constexpr AgendaStep<LocalStep> localAgenda[] = {
    {LocalStep::SimplifyAndPlanReadsWrites, localActions, CandidateSelection::All, AgendaStop::AfterScan},
};

struct UseCount {
    std::size_t first;
    std::size_t count;
    std::vector<OperationId> consumers;
};

struct Uses {
    std::unordered_map<ValueId, std::size_t, ValueIdHash> indexes;
    std::vector<std::pair<ValueId, UseCount>> ordered;

    void add(ValueId value, std::size_t member, OperationId consumer)
    {
        const auto [found, inserted] = indexes.try_emplace(value, ordered.size());
        if (inserted)
            ordered.emplace_back(value, UseCount{member, 1});
        else
            ++ordered[found->second].second.count;
        if (consumer) {
            auto& consumers = ordered[found->second].second.consumers;
            if (consumers.empty() || consumers.back() != consumer) consumers.push_back(consumer);
        }
    }
};

class NodePlanner {
public:
    NodePlanner(const Graph& graph, const Schedule& schedule, const Node& node, const ValueSet& boundaries,
                const ValueSet& visible, const ElementWidths& elements,
                const LocalOptions& options, const ActionContext& context)
        : graph_(graph), node_(node), boundaries_(boundaries), visible_(visible), elements_(elements), options_(options),
          context_(context), eventTwoLayer_(schedule.partitionMode == PartitionMode::EventTwoLayer),
          rules_(graph, node, boundaries, visible, options, plan_, stats_, &retainedDecoderValues_)
    {
        if (eventTwoLayer_) {
            for (const auto id : node.decodeFamilies) {
                const auto& family = schedule.decodeFamilies.at(id);
                retainedDecoderValues_.insert(family.input);
                for (const auto& row : family.rows) {
                    decoderRows_.insert(row.operation);
                    retainedDecoderValues_.insert(row.result);
                }
            }
        }
    }

    std::pair<LocalNode, LocalStats> run();

private:
    void planRegions();
    void planMember(std::size_t index, bool reuseStateReads);
    void reuseStateRead(std::size_t index, OperationId operation, OperationKind kind, ValueId result);
    void planAggregateRead(std::size_t index, bool planElementReads);
    void planElementRead(std::size_t index, std::size_t source, OperationId read,
                         std::span<const ValueId> args);
    void planAggregateWrite(std::size_t index);
    void planRowReads();
    void planCaches();
    bool persistentOperand(ValueId value) const;
    void simplifyAndPlanReadsWrites(const AgendaStep<LocalStep>& step);

    const Graph& graph_;
    const Node& node_;
    const ValueSet& boundaries_;
    const ValueSet& visible_;
    const ElementWidths& elements_;
    const LocalOptions& options_;
    const ActionContext& context_;
    bool eventTwoLayer_;
    LocalNode plan_;
    LocalStats stats_;
    ValueSet retainedDecoderValues_;
    std::unordered_set<OperationId, OperationIdHash> decoderRows_;
    simplify::LocalRules rules_;
    std::vector<std::size_t> guards_;
    std::vector<std::size_t> epochs_;
    std::vector<std::size_t> stateVersions_;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> positions_;
};

void NodePlanner::planRegions()
{
    if (!eventTwoLayer_ && node_.kind == NodeKind::Combinational) {
        if (options_.aggregates) {
            for (std::size_t i = 0; i < node_.members.size(); ++i)
                positions_.emplace(node_.members[i], i);
        }
        return;
    }
    const auto count = node_.members.size();
    guards_.resize(count, noNode);
    epochs_.resize(count);
    stateVersions_.resize(count);
    positions_.reserve(count);
    std::unordered_map<OperationId, std::size_t, OperationIdHash> writes;
    std::size_t epoch = 0;
    bool hasWrites = false;
    for (std::size_t i = 0; i < count; ++i) {
        const auto operation = node_.members[i];
        positions_.emplace(operation, i);
        epochs_[i] = epoch;
        const auto kind = graph_.opKind(operation);
        if (isRead(kind)) {
            const auto state = stateDeclaration(graph_, operation);
            if (const auto found = writes.find(state); found != writes.end())
                stateVersions_[i] = found->second;
        } else if (!removableLocally(graph_, operation)) {
            ++epoch;
            if (isWrite(kind)) {
                hasWrites = true;
                writes[stateDeclaration(graph_, operation)] = i + 1;
            }
        }
    }
    if (eventTwoLayer_ ? !hasWrites : node_.kind != NodeKind::Write)
        return;
    auto guards = planGuardedWrites(graph_, node_, visible_, eventTwoLayer_, &retainedDecoderValues_);
    for (const auto& run : guards.runs) {
        for (std::size_t i = run.begin; i < run.end; ++i)
            guards_[i] = run.begin;
        for (const auto member : run.producers)
            guards_[member] = run.begin;
    }
    for (const auto& [write, producers] : guards.producers) {
        const auto owner = positions_.at(write);
        guards_[owner] = owner;
        for (const auto member : producers)
            guards_[member] = owner;
    }
    for (std::size_t i = 0; i < guards.shared.size(); ++i) {
        for (const auto member : guards.shared[i].producers)
            guards_[member] = count + i;
        for (const auto target : guards.shared[i].targets)
            guards_[target] = target;
    }
    if (!guards.deferred.empty() || !guards.runs.empty() || !guards.shared.empty())
        plan_.guards = std::make_shared<const GuardedWrites>(std::move(guards));
}

void NodePlanner::planAggregateRead(std::size_t index, bool planElementReads)
{
    const auto operation = node_.members[index];
    auto& rewrite = plan_.members[index];
    if (graph_.opKind(operation) != op::sliceArray || rewrite.omit ||
        rewrite.replacement || rewrite.expression >= 0)
        return;
    const auto result = graph_.opResults(operation).front();
    const auto args = graph_.opOperands(operation);
    if (!scalarLogic(graph_, result) || args.size() < 2)
        return;
    const auto snapshot = args.front();
    const auto type = graph_.valueLogicalType(snapshot);
    if (type.shape.size() != args.size() - 1 || rules_.published(snapshot))
        return;
    const auto read = graph_.valueDef(snapshot);
    if (!read)
        return;
    const auto users = graph_.valueUsers(snapshot);
    if (users.size() != 1 || users.front().operation != operation)
        return;
    // The snapshot can be replaced by an element read only before any
    // intervening effect and within the same guard.
    const auto found = positions_.find(read);
    if (found == positions_.end() || found->second >= index || !rules_.sameRegion(found->second, index))
        return;
    // Event guard ownership already proves no prior write to the
    // sampled state and no intervening external effect. Outside guards
    // sameRegion still distinguishes every state write.
    if (!eventTwoLayer_ && rules_.guardOf(index) != noNode && epochs_[found->second] != epochs_[index])
        return;
    const auto kind = graph_.opKind(read);
    if (kind == op::registerReadPort && planElementReads) {
        const Action action{planElementReadAction, alwaysLegal, alwaysWorthwhile,
                            [&](std::size_t source) { planElementRead(index, source, read, args); }};
        tryAction(context_, action, found->second);
    } else if (kind == op::arrayCreate && args.size() == 2) {
        rules_.simplifyArrayCreateRead(index, found->second, result, args, read);
    }
}

void NodePlanner::planElementRead(std::size_t index, std::size_t source, OperationId read,
                                  std::span<const ValueId> args)
{
    LocalExpression expression{op::sliceArray};
    expression.state = stateDeclaration(graph_, read);
    for (const auto arg : args.subspan(1))
        expression.parts.push_back({plan_.canonical(arg), 0, 0});
    saveLocalExpression(plan_, plan_.members[index], std::move(expression));
    plan_.members[source].omit = true;
    ++stats_.aggregateReads;
}

void NodePlanner::planAggregateWrite(std::size_t index)
{
    const auto operation = node_.members[index];
    const auto kind = graph_.opKind(operation);
    namespace sim = dialect::grhsim::op;
    if (kind != sim::registerWriteArrayPort && kind != sim::registerWriteArrayMaskPort)
        return;
    const auto state = stateDeclaration(graph_, operation);
    const auto type = dialect::grh::stateLogicalType(graph_, state);
    const auto args = graph_.opOperands(operation);
    const std::size_t dataSlot = args.size() - (kind == sim::registerWriteArrayMaskPort ? 2 : 1);
    if (type.shape.size() != dataSlot - 2 || !scalarLogic(graph_, args[dataSlot]) ||
        graph_.valueWidth(args[dataSlot]) != type.leafWidth())
        return;
    if (kind == sim::registerWriteArrayMaskPort && !scalarLogic(graph_, args.back()))
        return;
    plan_.members[index].directArrayWrite = true;
    ++stats_.aggregateWrites;
}

void NodePlanner::planRowReads()
{
    // Preserve the row's snapshot whenever it is published or consumed across
    // a guard or effect. Within one region each projection can load its lanes
    // at the use site and the intermediate row can be dropped.
    for (std::size_t index = 0; index < node_.members.size(); ++index) {
        const auto read = node_.members[index];
        auto& sourcePlan = plan_.members[index];
        const auto kind = graph_.opKind(read);
        if ((kind != op::sliceArray && !isRead(kind)) || sourcePlan.omit ||
            sourcePlan.replacement || sourcePlan.expression >= 0)
            continue;
        const auto result = graph_.opResults(read).front();
        const auto type = graph_.valueLogicalType(result);
        if (type.kind != ValueType::Logic || (type.shape.empty() && type.width <= 64) || rules_.published(result))
            continue;
        const auto users = graph_.valueUsers(result);
        if (users.empty())
            continue;
        std::vector<std::pair<std::size_t, LocalExpression>> projections;
        const auto readOperands = graph_.opOperands(read);
        const bool stateRead = isRead(kind);
        const auto rowIndices = stateRead ? readOperands : readOperands.subspan(1);
        const auto array = stateRead ? ValueId{} : plan_.canonical(readOperands.front());
        const auto state = stateRead ? stateDeclaration(graph_, read) : OperationId{};
        // A packed partial state read can span several physical lanes even though
        // its result type is scalar. Budget projections using the source lanes.
        const auto leaf = kind == op::registerReadArrayPort && type.shape.empty()
            ? dialect::grh::stateLogicalType(graph_, state).leafWidth() : type.leafWidth();
        for (const auto& user : users) {
            const auto found = positions_.find(user.operation);
            if (found == positions_.end() || found->second <= index || user.operandIndex != 0 ||
                !rules_.sameRegion(index, found->second) ||
                (!eventTwoLayer_ && !epochs_.empty() && epochs_[index] != epochs_[found->second]))
                break;
            const auto useIndex = found->second;
            const auto& usePlan = plan_.members[useIndex];
            if (usePlan.omit || usePlan.replacement || usePlan.expression >= 0)
                break;
            const auto useKind = graph_.opKind(user.operation);
            if (useKind != op::sliceArray && useKind != op::sliceStatic && useKind != op::assign)
                break;
            const auto useResult = graph_.opResults(user.operation).front();
            if (!scalarLogic(graph_, useResult))
                break;
            const auto useWidth = graph_.valueWidth(useResult);
            int64_t low = 0;
            if (useKind == op::sliceStatic) {
                low = readAttribute<int64_t>(graph_, user.operation, "sliceStart").value();
                if (low < 0 || low >= type.width || useWidth > type.width - low)
                    break;
            }
            if (useKind == op::assign && (type.shape.empty() || useWidth != type.width))
                break;
            if (useKind != op::sliceArray &&
                (leaf > emit::nativeWidthLimit || useWidth > emit::nativeWidthLimit ||
                 (low % leaf + useWidth + leaf - 1) / leaf > emit::inlineReadLanes))
                break;
            LocalExpression expression{useKind};
            expression.state = state;
            expression.rowRead = read;
            expression.array = array;
            expression.readLow = low;
            for (const auto arg : rowIndices)
                expression.parts.push_back({plan_.canonical(arg), 0, 0});
            if (useKind == op::sliceArray) {
                const auto elementIndices = graph_.opOperands(user.operation).subspan(1);
                for (const auto arg : elementIndices)
                    expression.parts.push_back({plan_.canonical(arg), 0, 0});
            }
            projections.emplace_back(useIndex, std::move(expression));
        }
        if (projections.size() != users.size())
            continue;
        for (auto& [useIndex, expression] : projections)
            saveLocalExpression(plan_, plan_.members[useIndex], std::move(expression));
        sourcePlan.omit = true;
        ++stats_.rowReadsElided;
        stats_.projectedReads += projections.size();
    }
}

bool NodePlanner::persistentOperand(ValueId value) const
{
    if (!scalarLogic(graph_, value) || (!boundaries_.contains(value) && !graph_.valueIsInput(value)))
        return false;
    const auto width = graph_.valueWidth(value);
    return width <= 64 ||
        (width <= 128 && node_.members.size() <= 1024 && !elements_.contains(value));
}

void NodePlanner::planMember(std::size_t index, bool reuseStateReads)
{
    const auto operation = node_.members[index];
    if (!removableLocally(graph_, operation))
        return;
    const auto kind = graph_.opKind(operation);
    const auto args = graph_.opOperands(operation);
    const auto results = graph_.opResults(operation);
    if (results.size() != 1 || !scalarLogic(graph_, results.front()))
        return;
    const auto result = results.front();
    const bool native = nativeScalar(graph_, result);
    if (!native && !options_.knownBits && !options_.wideSlices)
        return;
    if (eventTwoLayer_)
        rules_.importConstants(args);
    if (isRead(kind)) {
        if (native && options_.loads && reuseStateReads) {
            const Action action{reuseStateReadAction, alwaysLegal, alwaysWorthwhile,
                                [&](std::size_t member) { reuseStateRead(member, operation, kind, result); }};
            tryAction(context_, action, index);
        }
        rules_.simplifyReadResult(index, operation, result, args, native);
    } else {
        rules_.simplifyMember(index, operation, kind, result, args, native);
    }
}

void NodePlanner::reuseStateRead(std::size_t index, OperationId operation, OperationKind kind, ValueId result)
{
    simplify::LocalRules::Expression expression{kind, graph_.valueWidth(result), graph_.valueSigned(result), 0,
                                                stateDeclaration(graph_, operation)};
    expression.region = rules_.expressionRegion(index);
    expression.stateVersion = stateVersions_.empty() ? 0 : stateVersions_[index];
    auto& rewrite = plan_.members[index];
    rewrite.replacement = rules_.commonValue(operation, result, expression);
    if (rewrite.replacement.valid())
        ++stats_.loadElisions;
}

void NodePlanner::planCaches()
{
    const bool provenance = core::detail::firrtlProvenanceEnabled();
    const auto constant = [&](ValueId value) {
        return eventTwoLayer_ && !retainedDecoderValues_.contains(value) && simplify::logicConstant(graph_, value);
    };
    const auto regionOf = [&](std::size_t member) {
        return eventTwoLayer_ ? rules_.expressionRegion(member) : rules_.guardOf(member);
    };
    std::unordered_map<std::size_t, Uses> conditionUses;
    for (std::size_t i = 0; i < node_.members.size(); ++i) {
        const auto operation = node_.members[i];
        const auto& rewrite = plan_.members[i];
        if (rewrite.omit || rewrite.replacement.valid() || rewrite.expression >= 0 || graph_.opKind(operation) != op::mux)
            continue;
        const auto condition = plan_.canonical(graph_.opOperands(operation).front());
        if (nativeScalar(graph_, condition) && rules_.availableIn(condition, i) && !constant(condition))
            conditionUses[regionOf(i)].add(condition, i, provenance ? operation : OperationId{});
    }
    if (options_.selects) {
        for (const auto& [region, uses] : conditionUses) {
            for (const auto& [value, use] : uses.ordered) {
                if (use.count > 1) {
                    plan_.conditions.push_back({value, use.first, rules_.guardOf(use.first), use.consumers});
                    stats_.conditionElisions += use.count - 1;
                }
            }
        }
    }
    std::unordered_map<std::size_t, Uses> loadUses;
    for (std::size_t i = 0; options_.loads && i < node_.members.size(); ++i) {
        const auto operation = node_.members[i];
        const auto& rewrite = plan_.members[i];
        if (rewrite.omit || decoderRows_.contains(operation) || !removableLocally(graph_, operation))
            continue;
        const auto region = regionOf(i);
        const auto condition = options_.selects && !rewrite.replacement.valid() && rewrite.expression < 0 &&
            !rewrite.hasProgSynth() && graph_.opKind(operation) == op::mux
            ? plan_.canonical(graph_.opOperands(operation).front()) : ValueId{};
        bool firstOperand = true;
        auto recordOperand = [&](ValueId operand) {
            if (std::exchange(firstOperand, false) && condition == operand) {
                const auto cache = conditionUses.find(region);
                if (cache != conditionUses.end()) {
                    const auto found = cache->second.indexes.find(condition);
                    if (found != cache->second.indexes.end() &&
                        cache->second.ordered[found->second].second.first < i)
                        return;
                }
            }
            if (persistentOperand(operand) && !constant(operand))
                loadUses[region].add(operand, i, provenance ? operation : OperationId{});
        };
        if (const auto* dp = plan_.discretePopSum(rewrite)) {
            for (const auto b : dp->bits) recordOperand(plan_.canonical(b));
        } else if (const auto* sp = plan_.smallPriority(rewrite)) {
            for (const auto c : sp->conditions) recordOperand(plan_.canonical(c));
            recordOperand(plan_.canonical(sp->fallback));
        } else if (const auto* oh = plan_.ohToUInt(rewrite)) {
            recordOperand(plan_.canonical(oh->source));
        } else if (const auto* wb = plan_.wideByteNonZero(rewrite)) {
            recordOperand(plan_.canonical(wb->source));
        } else if (const auto* ms = plan_.matrixSimd(rewrite)) {
            if (rewrite.matrixSimdOutput == 0) {
                for (const auto sv : ms->sharedVals) recordOperand(plan_.canonical(sv));
                for (const auto mv : ms->matVals) recordOperand(plan_.canonical(mv));
            }
            if (rewrite.matrixSimdOutput >= 0 &&
                static_cast<std::size_t>(rewrite.matrixSimdOutput) < ms->colResiduals.size()) {
                for (const auto rv : ms->colResiduals[static_cast<std::size_t>(rewrite.matrixSimdOutput)])
                    recordOperand(plan_.canonical(rv));
            }
        } else if (const auto* pm = plan_.maskedPopMatrix(rewrite)) {
            // Only cache shared scalar selectors; keep `dataVals` directly addressable in
            // persistent pools (`grh_storage_0[base + c]`) for direct byte-lane AVX-512 loads.
            if ((rewrite.maskedPopMatrixOutput & 0x100) != 0) {
                for (const auto sv : pm->selectors0) recordOperand(plan_.canonical(sv));
                for (const auto sv : pm->selectors1) recordOperand(plan_.canonical(sv));
            }
        } else if (const auto* rt = plan_.reductionTile(rewrite)) {
            // Keep `sels`, `dataVals`, and `pt.dataVals` directly addressable in contiguous
            // pools/frame arrays for 64-byte AVX-512 tiled loads (and zero frame bloat!).
            for (const auto& pt : rt->packedTiles) recordOperand(plan_.canonical(pt.selMask));
            for (const auto rv : rt->residuals) recordOperand(plan_.canonical(rv));
        } else {
            localOperands(graph_, plan_, operation, rewrite, recordOperand);
        }
    }
    for (const auto& [region, uses] : loadUses) {
        for (const auto& [value, use] : uses.ordered) {
            if (use.count > 1) {
                plan_.loads.push_back({value, use.first, rules_.guardOf(use.first), use.consumers});
                stats_.loadElisions += use.count - 1;
            }
        }
    }
    std::ranges::stable_sort(plan_.loads, {}, &LocalCache::member);
    std::ranges::sort(plan_.conditions, {}, &LocalCache::member);
}

std::pair<LocalNode, LocalStats> NodePlanner::run()
{
    stats_.members = node_.members.size();
    plan_.members.resize(stats_.members);
    const bool combinational = !eventTwoLayer_ && node_.kind == NodeKind::Combinational;
    const bool hasEffect = eventTwoLayer_ && std::ranges::any_of(node_.members, [&](OperationId operation) {
        return !removableLocally(graph_, operation);
    });
    const bool eligibleNode = eventTwoLayer_ ? !hasEffect || options_.effectNodes
                                              : combinational || options_.effectNodes;
    if (eligibleNode &&
        (options_.widths || options_.cse || options_.dead || options_.selects || options_.loads ||
         options_.knownBits || options_.wideSlices || options_.aggregates) &&
        std::ranges::none_of(node_.members, [&](OperationId operation) {
            return graph_.opKind(operation) == simplify::fixedPoint ||
                   (!eventTwoLayer_ && combinational && !removableLocally(graph_, operation));
        })) {
        runAgenda(std::span<const AgendaStep<LocalStep>>{localAgenda}, [&](const auto& step) {
            switch (step.work) {
            case LocalStep::SimplifyAndPlanReadsWrites:
                simplifyAndPlanReadsWrites(step);
                break;
            }
        });
    }
    rules_.countMaskElisions();
    return {std::move(plan_), stats_};
}

void NodePlanner::simplifyAndPlanReadsWrites(const AgendaStep<LocalStep>& step)
{
    planRegions();
    rules_.setRegions(guards_, epochs_, positions_);
    rules_.reserve(stats_.members);

    const bool reuseStateReads = step.enables(reuseStateReadAction);
    const bool planElementReads = step.enables(planElementReadAction);
    const Action directWrite{planAggregateWriteAction, alwaysLegal, alwaysWorthwhile,
                             [&](std::size_t member) { planAggregateWrite(member); }};
    const bool planDirectWrites = step.enables(directWrite.name);
    for (std::size_t i = 0; i < node_.members.size(); ++i) {
        if (decoderRows_.contains(node_.members[i]))
            continue;
        planMember(i, reuseStateReads);
        if (options_.aggregates) {
            planAggregateRead(i, planElementReads);
            if (planDirectWrites)
                tryAction(context_, directWrite, i);
        }
    }
    if (options_.aggregates) {
        const Action rowReads{planRowReadsAction, alwaysLegal, alwaysWorthwhile,
                              [&](const Node&) { planRowReads(); }};
        if (step.enables(rowReads.name))
            tryAction(context_, rowReads, node_);
    }
    if (options_.dead)
        rules_.dropDead();
    // Module E Phase-2 + Phase-3 local synthesis passes (run strictly after dropDead, before planCaches).
    if (!positions_.empty()) {
        // P3E.1 must run BEFORE planLocalDiscreteIdioms so it sees raw `popcount(bitpack(bitAnd(...)))`.
        progsynth::planLocalMaskedPopMatrix(graph_, node_, boundaries_, positions_, guards_, epochs_,
                                            visible_, retainedDecoderValues_, decoderRows_, plan_, stats_);
        progsynth::planLocalDiscreteIdioms(graph_, node_, boundaries_, positions_, guards_, epochs_,
                                           visible_, retainedDecoderValues_, decoderRows_, plan_, stats_);
        progsynth::planLocalOhToUInt(graph_, node_, boundaries_, positions_, guards_, epochs_,
                                     visible_, retainedDecoderValues_, decoderRows_, plan_, stats_);
        progsynth::planLocalWideByteNonZero(graph_, node_, boundaries_, positions_, guards_, epochs_,
                                            visible_, retainedDecoderValues_, decoderRows_, plan_, stats_);
        progsynth::planLocalMatrixSimd(graph_, node_, boundaries_, positions_, guards_, epochs_,
                                       visible_, retainedDecoderValues_, decoderRows_, plan_, stats_);
        // P3E.4 runs AFTER planLocalMatrixSimd to tile giant segmented/unsegmented masked-OR trees.
        progsynth::planLocalReductionTile(graph_, node_, boundaries_, positions_, guards_, epochs_,
                                          visible_, retainedDecoderValues_, decoderRows_, plan_, stats_);
    }
    if (options_.loads || options_.selects) {
        const Action caches{planCachesAction, alwaysLegal, alwaysWorthwhile,
                            [&](const Node&) { planCaches(); }};
        if (step.enables(caches.name))
            tryAction(context_, caches, node_);
    }
}

ValueSet boundaryValues(const Schedule& schedule)
{
    ValueSet boundaries;
    boundaries.reserve(schedule.boundaries.size());
    for (const auto& boundary : schedule.boundaries)
        boundaries.emplace(boundary.value);
    return boundaries;
}

} // namespace

LocalStats& LocalStats::operator+=(const LocalStats& rhs)
{
    members += rhs.members;
    maskElisions += rhs.maskElisions;
    cse += rhs.cse;
    copy += rhs.copy;
    dead += rhs.dead;
    loadElisions += rhs.loadElisions;
    conditionElisions += rhs.conditionElisions;
    selectLogic += rhs.selectLogic;
    selectChains += rhs.selectChains;
    knownConstants += rhs.knownConstants;
    knownMasks += rhs.knownMasks;
    knownIdentities += rhs.knownIdentities;
    knownSelects += rhs.knownSelects;
    wideSlices += rhs.wideSlices;
    aggregateReads += rhs.aggregateReads;
    rowReadsElided += rhs.rowReadsElided;
    projectedReads += rhs.projectedReads;
    aggregateWrites += rhs.aggregateWrites;
    discretePopSums += rhs.discretePopSums;
    smallPriorities += rhs.smallPriorities;
    ohToUInts += rhs.ohToUInts;
    wideByteNonZeros += rhs.wideByteNonZeros;
    wideByteNonZeroLanes += rhs.wideByteNonZeroLanes;
    matrixSimds += rhs.matrixSimds;
    matrixSimdOutputs += rhs.matrixSimdOutputs;
    sharedPermMatrices += rhs.sharedPermMatrices;
    maskedPopMatrices += rhs.maskedPopMatrices;
    maskedPopMatrixOutputs += rhs.maskedPopMatrixOutputs;
    reductionTiles += rhs.reductionTiles;
    reductionTileTerms += rhs.reductionTileTerms;
    return *this;
}

LocalPlan buildLocalPlan(const Graph& graph, const Schedule& schedule,
                         const LocalOptions& options, std::size_t threads)
{
    const guide::Model model;
    const ActionContext context{schedule, model};
    const auto boundaries = boundaryValues(schedule);
    const auto elements = options.loads ? planElements(graph) : ElementWidths{};
    auto visible = boundaries;
    visible.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
    LocalPlan plan;
    plan.options = options;
    plan.nodes.resize(schedule.nodes.size());
    std::vector<LocalStats> stats(schedule.nodes.size());
    simplify::parallelFor(schedule.nodes.size(), threads, [&](std::size_t i) {
        auto result = NodePlanner(graph, schedule, schedule.nodes[i], boundaries, visible,
                                  elements, options, context).run();
        plan.nodes[i] = std::move(result.first);
        stats[i] = result.second;
    });
    for (std::size_t i = 0; i < stats.size(); ++i) {
        plan.stats += stats[i];
        if (schedule.partitionMode == PartitionMode::EventTwoLayer) {
            const auto event = schedule.nodes[i].snEvent->kind;
            plan.byEvent[event == EventKind::Top ? 0 : 1] += stats[i];
        } else {
            plan.byKind[static_cast<std::size_t>(schedule.nodes[i].kind)] += stats[i];
        }
    }
    if (const char* logEnv = core::generationOption("progsynth-log-stats");
        logEnv && std::string_view(logEnv) == "1") {
        std::fprintf(stderr,
                     "[grhsim-progsynth local] discretePopSums=%zu smallPriorities=%zu ohToUInts=%zu "
                     "wideByteNonZeros=%zu (lanes=%zu) matrixSimds=%zu (outputs=%zu, sharedPerm=%zu) "
                     "maskedPopMatrices=%zu (outputs=%zu) reductionTiles=%zu (terms=%zu)\n",
                     plan.stats.discretePopSums, plan.stats.smallPriorities, plan.stats.ohToUInts,
                     plan.stats.wideByteNonZeros, plan.stats.wideByteNonZeroLanes,
                     plan.stats.matrixSimds, plan.stats.matrixSimdOutputs, plan.stats.sharedPermMatrices,
                     plan.stats.maskedPopMatrices, plan.stats.maskedPopMatrixOutputs,
                     plan.stats.reductionTiles, plan.stats.reductionTileTerms);
    }
    return plan;
}

void replayLocalNodes(const Graph& graph, const Schedule& schedule, const LocalOptions& options,
                      std::size_t threads,
                      const std::function<void(std::size_t, const LocalNode&, const LocalStats&)>& check)
{
    const guide::Model model;
    const ActionContext context{schedule, model};
    const auto boundaries = boundaryValues(schedule);
    const auto elements = options.loads ? planElements(graph) : ElementWidths{};
    auto visible = boundaries;
    visible.insert(schedule.cones.visible.begin(), schedule.cones.visible.end());
    simplify::parallelFor(schedule.nodes.size(), threads, [&](std::size_t i) {
        const auto [node, stats] = NodePlanner(graph, schedule, schedule.nodes[i], boundaries, visible,
                                               elements, options, context).run();
        check(i, node, stats);
    });
}

} // namespace wolvrix::lib::transform::partition
