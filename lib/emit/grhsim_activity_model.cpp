#include "emit/grhsim_activity_model.hpp"

#include <algorithm>
#include <bit>
#include <deque>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::emit
{
    using namespace grh;

    namespace
    {
        std::string_view backendCostFamily(std::string_view name)
        {
            if (name.starts_with("dispatch.")) return "dispatch";
            if (name.starts_with("event.")) return "commit.event";
            if (name.starts_with("enable.")) return "commit.enable";
            if (name.starts_with("enabled.")) return "commit.enabled";
            if (name.starts_with("changed.")) return "commit.changed";
            if (name.starts_with("coverage.")) return "coverage";

            if (name.starts_with("compute.constant.")) return "compute.constant";
            if (name.starts_with("compute.state_read.")) return "compute.state";
            if (name.starts_with("compute.memory_read.")) return "compute.memory";
            if (name.starts_with("compute.side_effect.")) return "compute.side_effect";
            if (name.starts_with("compute.scalar.")) return "compute.scalar";

            // Keep slice/index paths separate from ordinary wordwise helpers:
            // dynamic index normalization and cross-word merge have different
            // runtime control even when they produce the same output words.
            if (name.starts_with("compute.wide.helper.kSlice") ||
                name.starts_with("compute.wide.helper_cross_word") ||
                name.starts_with("compute.wide.helper.index_"))
                return "compute.wide.slice";
            if (name.starts_with("compute.wide.helper.kCountTrailingZeros") ||
                name.starts_with("compute.wide.helper.kCountOnes") ||
                name.starts_with("compute.wide.helper.kGrayDecode") ||
                name.starts_with("compute.wide.helper.ctz_"))
                return "wide_scan";
            if (name.starts_with("compute.wide.helper.kReduce") ||
                name.starts_with("compute.wide.helper.reduce_"))
                return "compute.wide.reduce";
            if (name.starts_with("compute.wide.helper.kConcat") ||
                name.starts_with("compute.wide.concat_"))
                return "compute.wide.concat";
            if (name.starts_with("compute.wide.helper.kReplicate") ||
                name.starts_with("compute.wide.helper.replication_"))
                return "compute.wide.replicate";
            if (name.starts_with("compute.wide.helper."))
                return "compute.wide.wordwise";
            if (name.starts_with("compute.wide."))
                return "compute.wide.shape";

            if (name.starts_with("compute.priority_") ||
                name.starts_with("compute.bool_reduce_") ||
                name == "compute.inverted_state_view_operations" ||
                name == "compute.bypassed_operations")
                return "compute.special";
            if (name.starts_with("compute.generic_") ||
                name == "compute.groups" || name == "compute.lowered_operations" ||
                name == "compute.scheduled_operations")
                return "compute.coverage";
            if (name.starts_with("compute.op.")) return "compute.generic";
            return {};
        }

        std::string mechanismUnit(std::string_view name)
        {
            // Dispatch and coverage are kept as separate structural axes.
            if (name == "dispatch.compute_batches") return "dispatch.compute_batch_sites";
            if (name == "dispatch.commit_batches") return "dispatch.commit_batch_sites";
            if (name == "dispatch.compute_words") return "dispatch.compute_word_slots";
            if (name == "dispatch.commit_words") return "dispatch.commit_word_slots";
            if (name == "dispatch.event_check_sites") return "dispatch.event_check_sites";
            if (name.starts_with("coverage.")) return "coverage." + std::string(name.substr(9));

            if (name == "event.inner_check_sites") return "commit.event_check_sites";
            if (name == "enable.dynamic_predicates" ||
                name == "enable.literal_true_groups" ||
                name == "enable.literal_false_groups")
                return "commit.enable_predicate_groups";
            if (name == "enabled.change_or_terms") return "commit.enable_change_or_terms";
            if (name == "enable.block_zero_tests") return "commit.enable_block_zero_tests";
            if (name == "enabled.scalar_block_comparisons") return "commit.enable_scalar_block_comparisons";
            if (name == "changed.scalar_comparisons_upper") return "commit.changed_scalar_comparisons";
            if (name == "changed.scalar_next_values_upper") return "commit.changed_scalar_prepares";
            if (name == "enabled.scalar_comparisons") return "commit.enable_scalar_comparisons";
            if (name == "enabled.scalar_next_values") return "commit.enable_scalar_prepares";
            if (name == "enabled.word_comparisons_upper") return "commit.enable_word_comparisons";
            if (name == "enabled.word_next_values") return "commit.enable_word_prepares";
            if (name == "enabled.mask_merge_words") return "commit.enable_mask_merge_words";
            if (name == "enabled.unconditional_word_stores") return "commit.enable_unconditional_word_stores";
            if (name == "enabled.fill_row_iterations") return "commit.enable_fill_row_iterations";
            if (name == "enabled.packed_fill_slice_words") return "commit.enable_packed_fill_slice_words";
            if (name == "enabled.memory_row_addresses") return "commit.enable_memory_row_addresses";
            if (name == "enabled.row_bounds_checks") return "commit.enable_row_bounds_checks";
            if (name == "changed.scalar_store_slots_upper") return "commit.changed_scalar_store_slots";
            if (name == "changed.reader_activation_calls_upper") return "commit.changed_reader_activation_calls";
            if (name == "changed.reader_targets_upper") return "commit.changed_reader_targets";
            if (name == "changed.row_selective_activation_calls_upper")
                return "commit.changed_row_selective_activation_calls";
            if (name == "changed.producer_dirty_bank_or_sites") return "commit.changed_producer_dirty_sites";

            // Constant/state/memory/side-effect shapes are already disjoint
            // families.  Preserve their suffix as a named mechanism axis.
            if (name.starts_with("compute.constant."))
                return "compute.constant." + std::string(name.substr(17));
            if (name.starts_with("compute.state_read."))
                return "compute.state." + std::string(name.substr(19));
            if (name.starts_with("compute.memory_read."))
                return "compute.memory." + std::string(name.substr(20));
            if (name.starts_with("compute.side_effect."))
                return "compute.side_effect." + std::string(name.substr(20));

            if (name.starts_with("compute.scalar."))
                return "compute.scalar." + std::string(name.substr(15));

            // Wide helper features are split by the loop/control mechanism;
            // helper kind remains in the unit name where it is informative.
            if (name == "compute.wide.helper_cross_word_merges" ||
                name == "compute.wide.helper.cross_word_merges")
                return "compute.wide.slice.cross_word_merges";
            if (name == "compute.wide.helper.index_normalizations")
                return "compute.wide.slice.index_normalizations";
            if (name == "compute.wide.helper.ctz_word_iterations")
                return "compute.wide.scan.word_iterations_upper";
            if (name == "compute.wide.helper.reduce_word_iterations")
                return "compute.wide.reduce.word_iterations";
            if (name == "compute.wide.helper.replication_lanes")
                return "compute.wide.replicate.lanes";
            if (name == "compute.wide.helper_operand_words")
                return "compute.wide.helper_input_words";
            if (name == "compute.wide.helper_output_words")
                return "compute.wide.helper_output_words";
            if (name == "compute.wide.helper_word_iterations")
                return "compute.wide.helper_word_iterations";
            if (name.starts_with("compute.wide.helper.kSlice"))
                return "compute.wide.slice.helper_sites." + std::string(name.substr(26));
            if (name.starts_with("compute.wide.helper.kReduce"))
                return "compute.wide.reduce.helper_sites." + std::string(name.substr(27));
            if (name.starts_with("compute.wide.helper.kReplicate"))
                return "compute.wide.replicate.helper_sites." + std::string(name.substr(30));
            if (name.starts_with("compute.wide.helper."))
                return "compute.wide.wordwise.helper_sites." + std::string(name.substr(20));
            if (name.starts_with("compute.wide."))
                return "compute.wide." + std::string(name.substr(13));

            if (name == "compute.generic_direct_state_views")
                return "compute.state.direct_visible_views";
            if (name.starts_with("compute.generic_"))
                return "compute.generic." + std::string(name.substr(16));
            if (name.starts_with("compute.op."))
                return "compute.generic.operation_sites." + std::string(name.substr(11));
            if (name.starts_with("compute.priority_"))
                return "compute.special." + std::string(name.substr(8));
            if (name.starts_with("compute.bool_reduce_"))
                return "compute.special." + std::string(name.substr(8));
            if (name == "compute.inverted_state_view_operations" ||
                name == "compute.bypassed_operations")
                return "compute.special." + std::string(name.substr(8));
            if (name == "compute.groups" || name == "compute.lowered_operations" ||
                name == "compute.scheduled_operations")
                return "coverage." + std::string(name.substr(8));
            return {};
        }

        void addMechanism(std::map<std::string, uint64_t> &units,
                          std::map<std::string, std::map<std::string, uint64_t>> &attribution,
                          std::string_view name, uint64_t count)
        {
            const auto unit = mechanismUnit(name);
            if (unit.empty()) return;
            units[unit] += count;
            attribution[unit][std::string(name)] += count;
        }
    }

    GrhSimBackendCostReport bucketizeGrhSimWork(const GrhSimWorkReport &work)
    {
        GrhSimBackendCostReport report;
        report.staticFeatures = work.staticFeatures;
        for (const auto &[mask, features] : work.conditionalFeatures)
        {
            for (const auto &[name, count] : features)
            {
                const auto family = backendCostFamily(name);
                if (family.empty())
                {
                    report.unbucketedFeatures[mask][name] += count;
                    continue;
                }
                report.conditionalFeatures[mask][std::string(family)][name] += count;
            }
        }
        return report;
    }

    GrhSimMechanismCostReport projectGrhSimMechanismUnits(
        const GrhSimBackendCostReport &backend)
    {
        GrhSimMechanismCostReport report;
        for (const auto &[name, count] : backend.staticFeatures)
        {
            const auto unit = mechanismUnit(name);
            if (unit.empty()) report.unmappedFeatures[0][name] += count;
            else addMechanism(report.staticUnits, report.staticAttribution, name, count);
        }
        for (const auto &[mask, families] : backend.conditionalFeatures)
        {
            for (const auto &[family, features] : families)
            {
                (void)family;
                for (const auto &[name, count] : features)
                {
                    const auto unit = mechanismUnit(name);
                    if (unit.empty()) report.unmappedFeatures[mask][name] += count;
                    else addMechanism(report.conditionalUnits[mask],
                                      report.conditionalAttribution[mask], name, count);
                }
            }
        }
        for (const auto &[mask, features] : backend.unbucketedFeatures)
            for (const auto &[name, count] : features)
                report.unmappedFeatures[mask][name] += count;
        return report;
    }

    static GrhSimWorkReport summarizeWork(const GrhSimExecutionPlan &plan,
                                          const GrhSimActivityReport &activity,
                                          GrhSimAttributedWorkReport *attribution)
    {
        if (plan.activationOverlays || plan.inputFullpass || plan.posedgeFullpass)
            throw std::invalid_argument("work summary requires ordinary dispatch/activation");
        GrhSimWorkReport report;
        using Site = GrhSimAttributedWorkReport::Site;
        const auto record = [&](Site::Kind kind, uint32_t supernode, GrhSimActivityMask mask,
                                const std::vector<OperationId> &operations, std::string_view prefix,
                                const std::map<std::string, uint64_t> &features) {
            if (attribution == nullptr || features.empty()) return;
            if (operations.empty())
            {
                for (const auto &[name, count] : features)
                    attribution->unattributedFeatures[mask][std::string(prefix) + name] += count;
                return;
            }
            Site site{kind, supernode, mask, operations, {}};
            for (const auto &[name, count] : features)
                site.features[std::string(prefix) + name] = count;
            attribution->sites.push_back(std::move(site));
        };
        std::unordered_map<OperationId, const GrhSimExecutionPlan::Write *, OperationIdHash> writers;
        for (const auto &write : plan.writes) writers.emplace(write.operation, &write);
        std::map<uint32_t, const GrhSimExecutionPlan::Group *> groups;
        std::map<uint32_t, GrhSimActivityMask> groupEvents;
        for (const auto &group : plan.groups)
        {
            groups.emplace(group.supernode, &group);
            if (group.phase == GrhSimExecutionPlan::Phase::Commit)
                for (auto op : group.operations) groupEvents[group.supernode] |= activity.eventMasks.at(op.index);
        }
        for (const auto &batch : plan.batches)
        {
            const std::string phase = batch.phase == GrhSimExecutionPlan::Phase::Compute ? "compute" : "commit";
            ++report.staticFeatures["dispatch." + phase + "_batches"];
            report.staticFeatures["dispatch." + phase + "_words"] += batch.words.size();
        }
        for (const auto &check : plan.commitEventChecks)
            report.staticFeatures["dispatch.event_check_sites"] += check.expression != "true";
        for (const auto &run : plan.commitWriteRuns)
        {
            if (!run.eventHandledByDispatch && run.eventExpression != "true")
            {
                ++report.conditionalFeatures[groupEvents.at(run.supernode)]["event.inner_check_sites"];
                if (attribution != nullptr)
                {
                    const auto &ops = groups.at(run.supernode)->operations;
                    if (run.begin >= run.end || run.end > ops.size())
                        throw std::invalid_argument("invalid commit run operation range");
                    record(Site::Kind::EventCheck, run.supernode, groupEvents.at(run.supernode),
                           std::vector<OperationId>(ops.begin() + run.begin, ops.begin() + run.end),
                           "event.", {{"inner_check_sites", 1}});
                }
            }
            for (std::size_t i = 0; i < run.enables.size(); ++i)
            {
                const auto &guard = run.enables[i];
                if (guard.blockSize)
                {
                    if (guard.blockSize > run.enables.size() - i)
                        throw std::invalid_argument("enable block exceeds its commit run");
                    GrhSimActivityMask blockMask = 0;
                    std::vector<OperationId> members;
                    for (std::size_t j = i; j < i + guard.blockSize; ++j)
                        for (auto op : run.enables[j].operations)
                        {
                            blockMask |= activity.eventMasks.at(op.index);
                            if (attribution) members.push_back(op);
                        }
                    ++report.conditionalFeatures[blockMask]["enable.block_zero_tests"];
                    record(Site::Kind::EnableCheck, run.supernode, blockMask, members, "",
                           {{"enable.block_zero_tests", 1}});
                }
                if (guard.operations.empty()) throw std::invalid_argument("empty enable group");
                GrhSimActivityMask mask = 0;
                for (auto op : guard.operations) mask |= activity.eventMasks.at(op.index);
                const auto proof = writers.at(guard.operations.front())->enableProof;
                const std::string feature = proof == GrhSimExecutionPlan::Predicate::Unknown
                    ? "enable.dynamic_predicates" : (proof == GrhSimExecutionPlan::Predicate::True
                        ? "enable.literal_true_groups" : "enable.literal_false_groups");
                ++report.conditionalFeatures[mask][feature];
                record(Site::Kind::EnableCheck, run.supernode, mask, guard.operations, "", {{feature, 1}});
            }
            for (const auto &body : run.bodies)
            {
                report.unmodeledCommitBodies += !body.unmodeledWork.empty();
                GrhSimActivityMask enabled = 0, changed = 0;
                for (auto op : body.operations)
                {
                    // A zero mask suppresses possible changes, NOT the event
                    // visit or data/merge/compare work in every lowering path.
                    if (writers.at(op)->enableProof != GrhSimExecutionPlan::Predicate::False)
                        enabled |= activity.eventMasks.at(op.index);
                    changed |= activity.writeMasks.at(op.index);
                }
                for (const auto &[name, count] : body.enabledWork)
                    report.conditionalFeatures[enabled]["enabled." + name] += count;
                for (const auto &[name, count] : body.changedWork)
                    report.conditionalFeatures[changed]["changed." + name] += count;
                record(Site::Kind::EnabledBody, run.supernode, enabled, body.operations, "enabled.", body.enabledWork);
                record(Site::Kind::ChangedBody, run.supernode, changed, body.operations, "changed.", body.changedWork);
            }
        }
        for (const auto &compute : plan.computeLowering)
        {
            report.unmodeledComputeGroups += !compute.unmodeledWork.empty();
            report.genericComputeOperations += compute.genericOperations.size();
            const auto *group = groups.at(compute.supernode);
            const auto mask = activity.computeGroupMasks.at(group->activeId);
            for (const auto &[name, count] : compute.features)
                report.conditionalFeatures[mask]["compute." + name] += count;
            if (attribution != nullptr)
            {
                if (compute.sites.empty())
                {
                    for (const auto &[name, count] : compute.features)
                        attribution->unattributedFeatures[mask]["compute." + name] += count;
                    continue;
                }
                std::map<std::string, uint64_t> totals;
                std::unordered_set<OperationId, OperationIdHash> remaining;
                for (auto op : compute.loweredOperations)
                    if (!remaining.insert(op).second) throw std::invalid_argument("duplicate lowered operation");
                for (auto op : compute.genericOperations)
                    if (!remaining.insert(op).second) throw std::invalid_argument("duplicate generic operation");
                for (const auto &site : compute.sites)
                {
                    for (auto op : site.operations)
                        if (remaining.erase(op) != 1) throw std::invalid_argument("invalid compute site membership");
                    for (const auto &[name, count] : site.features) totals[name] += count;
                    record(Site::Kind::Compute, compute.supernode, mask, site.operations, "compute.", site.features);
                }
                if (!remaining.empty() || totals != compute.features)
                    throw std::invalid_argument("compute site attribution does not conserve group work");
            }
        }
        report.staticFeatures["coverage.unmodeled_commit_writes"] = plan.unmodeledCommitWrites.size();
        report.staticFeatures["coverage.unmodeled_commit_bodies"] = report.unmodeledCommitBodies;
        report.staticFeatures["coverage.unmodeled_compute_groups"] = report.unmodeledComputeGroups;
        report.staticFeatures["coverage.generic_compute_operations"] = report.genericComputeOperations;
        return report;
    }

    GrhSimWorkReport summarizeGrhSimWork(const GrhSimExecutionPlan &plan,
                                       const GrhSimActivityReport &activity)
    {
        return summarizeWork(plan, activity, nullptr);
    }

    GrhSimAttributedWorkReport attributeGrhSimWork(const GrhSimExecutionPlan &plan,
                                                  const GrhSimActivityReport &activity)
    {
        GrhSimAttributedWorkReport result;
        result.summary = summarizeWork(plan, activity, &result);
        return result;
    }

    namespace
    {
        template <typename T> T attr(const Operation &op, std::string_view key, T fallback = {})
        {
            const auto value = op.attr(key);
            if (value) if (const auto *p = std::get_if<T>(&*value)) return *p;
            return fallback;
        }

        void append(GrhSimActivityRanges &ranges, uint32_t begin, uint32_t end, uint64_t mask)
        {
            if (begin >= end || mask == 0) return;
            if (!ranges.empty() && ranges.back().end == begin && ranges.back().mask == mask)
                ranges.back().end = end;
            else ranges.push_back({begin, end, mask});
        }

        GrhSimActivityRanges slice(const GrhSimActivityRanges &ranges, uint32_t begin, uint32_t width)
        {
            GrhSimActivityRanges result;
            for (const auto &r : ranges)
            {
                const uint64_t lo = std::max<uint64_t>(r.begin, begin);
                const uint64_t hi = std::min<uint64_t>(r.end, uint64_t(begin) + width);
                if (lo < hi) append(result, lo - begin, hi - begin, r.mask);
            }
            return result;
        }

        uint32_t width(const Graph &graph, ValueId value)
        {
            // Non-logic values carry one abstract lane, never a fabricated bit width.
            return graph.valueType(value) == ValueType::Logic
                ? static_cast<uint32_t>(std::max<int32_t>(1, graph.valueWidth(value))) : 1;
        }

        const char *stateKey(OperationKind kind)
        {
            switch (kind)
            {
            case OperationKind::kRegisterReadPort: return "regSymbol";
            case OperationKind::kLatchReadPort: return "latchSymbol";
            case OperationKind::kMemoryReadPort: return "memSymbol";
            default: return nullptr;
            }
        }

        GrhSimEventActivity resolveEvent(const Graph &graph, ValueId value,
                                         const GrhSimActivitySeeds &seeds, bool &resolved)
        {
            bool inverted = false;
            std::unordered_set<ValueId, ValueIdHash> seen;
            while (seen.insert(value).second)
            {
                if (const auto it = seeds.events.find(value); it != seeds.events.end())
                {
                    resolved = true;
                    auto event = it->second;
                    if (inverted) std::swap(event.posedge, event.negedge);
                    event.anyedge |= event.posedge | event.negedge;
                    return event;
                }
                if (graph.valueWidth(value) != 1) break;
                const auto id = graph.valueDef(value);
                if (!id.valid()) break;
                const auto kind = graph.opKind(id);
                if (kind != OperationKind::kAssign && kind != OperationKind::kNot &&
                    kind != OperationKind::kLogicNot) break;
                const auto ops = graph.opOperands(id);
                if (ops.size() != 1 || graph.valueWidth(ops[0]) != 1) break;
                if (kind != OperationKind::kAssign) inverted = !inverted;
                value = ops[0];
            }
            resolved = false;
            return {kGrhSimUnknownActivity, kGrhSimUnknownActivity, kGrhSimUnknownActivity};
        }
    }

    GrhSimActivityMask grhsimActivityInRange(const GrhSimActivityRanges &ranges, uint32_t begin, uint32_t end)
    {
        GrhSimActivityMask mask = 0;
        for (const auto &r : ranges)
        {
            if (r.begin >= end) break;
            if (r.end > begin) mask |= r.mask;
        }
        return mask;
    }

    GrhSimActivityReport analyzeGrhSimActivity(const Graph &graph, const GrhSimExecutionPlan &plan,
                                              const GrhSimActivitySeeds &seeds, bool preserveBitRanges)
    {
        return analyzeGrhSimActivity(graph, plan, seeds, GrhSimActivityOptions{
            .preserveBitRanges = preserveBitRanges,
            .unseededEvents = GrhSimUnseededEvents::OpaqueControl,
            .honorProvedWriteGuards = false});
    }

    GrhSimActivityReport analyzeGrhSimActivity(const Graph &graph, const GrhSimExecutionPlan &plan,
                                              const GrhSimActivitySeeds &seeds, const GrhSimActivityOptions &options)
    {
        const bool preserveBitRanges = options.preserveBitRanges;
        if (graph.id() != plan.graph) throw std::invalid_argument("activity plan belongs to a different graph");
        if (plan.inputFullpass || plan.posedgeFullpass || plan.activationOverlays)
            throw std::invalid_argument("activity envelope does not model fullpass/activation overlays");
        GrhSimActivityReport report;
        const auto allValues = graph.values();
        const auto allOps = graph.operations();
        std::size_t valueCount = 1, opCount = 1;
        for (auto id : allValues) valueCount = std::max(valueCount, std::size_t(id.index) + 1);
        for (auto id : allOps) opCount = std::max(opCount, std::size_t(id.index) + 1);

        report.values.resize(valueCount);
        report.operationMasks.assign(opCount, 0);
        report.eventMasks.assign(opCount, 0);
        report.writeMasks.assign(opCount, 0);

        std::vector<uint32_t> valWidths(valueCount, 1u);
        for (auto id : allValues)
        {
            valWidths[id.index] = width(graph, id);
        }

        std::vector<uint64_t> guards(opCount, 0);
        std::vector<uint8_t> guarded(opCount, 0), queued(opCount, 0);
        std::vector<std::vector<ValueId>> derivedEvents(opCount);
        std::vector<const GrhSimExecutionPlan::Write *> writes(opCount, nullptr);
        std::vector<uint32_t> opStateId(opCount, UINT32_MAX);
        std::vector<uint32_t> writeStateId(opCount, UINT32_MAX);

        std::unordered_map<std::string_view, uint32_t> stateIdByName;
        stateIdByName.reserve(plan.writes.size() + plan.states.size() + 1024);
        std::vector<std::string_view> stateNames;
        stateNames.reserve(plan.writes.size() + plan.states.size() + 1024);
        std::vector<std::vector<OperationId>> stateReadersById;
        stateReadersById.reserve(plan.writes.size() + plan.states.size() + 1024);
        auto internState = [&](std::string_view sym) -> uint32_t {
            auto [it, inserted] = stateIdByName.try_emplace(sym, static_cast<uint32_t>(stateNames.size()));
            if (inserted)
            {
                stateNames.push_back(sym);
                stateReadersById.emplace_back();
            }
            return it->second;
        };

        for (auto id : allOps)
        {
            const auto kind = graph.opKind(id);
            if (const auto *key = stateKey(kind))
            {
                std::string_view sym{};
                if (const auto *a = graph.opAttr(id, key))
                {
                    if (const auto *s = std::get_if<std::string>(a)) sym = *s;
                }
                const uint32_t sid = internState(sym);
                opStateId[id.index] = sid;
                stateReadersById[sid].push_back(id);
            }
        }

        // Memoized event resolution per ValueId
        std::vector<int8_t> eventResState(valueCount, -1); // -1 uncached, 0 unresolved, 1 resolved
        std::vector<GrhSimEventActivity> eventResVal(valueCount);
        std::unordered_map<uint32_t, std::vector<OperationId>> derivedEventUsers;
        for (const auto &event : plan.events)
        {
            if (event.operation.graph != graph.id() || event.operation.index >= opCount ||
                event.values.size() != event.edges.size()) throw std::invalid_argument("invalid event plan");
            guarded[event.operation.index] = 1;
            for (std::size_t i = 0; i < event.values.size(); ++i)
            {
                const ValueId evVal = event.values[i];
                bool resolved = false;
                GrhSimEventActivity e{};
                if (evVal.index < valueCount && eventResState[evVal.index] >= 0)
                {
                    resolved = (eventResState[evVal.index] == 1);
                    e = eventResVal[evVal.index];
                }
                else
                {
                    e = resolveEvent(graph, evVal, seeds, resolved);
                    if (evVal.index < valueCount)
                    {
                        eventResState[evVal.index] = resolved ? 1 : 0;
                        eventResVal[evVal.index] = e;
                    }
                }
                report.unresolvedEvents += !resolved;
                if (!resolved && options.unseededEvents == GrhSimUnseededEvents::SeededRootsOnly)
                {
                    ++report.residualEventReferences;
                    continue;
                }
                if (!resolved && options.unseededEvents == GrhSimUnseededEvents::ValueDependencies)
                {
                    derivedEvents[event.operation.index].push_back(evVal);
                    derivedEventUsers[evVal.index].push_back(event.operation);
                    ++report.derivedEventReferences;
                    continue;
                }
                const auto &edge = event.edges[i];
                guards[event.operation.index] |= edge == "posedge" ? e.posedge
                    : edge == "negedge" ? e.negedge : e.anyedge;
            }
        }
        for (const auto &write : plan.writes)
        {
            if (write.operation.graph != graph.id() || write.operation.index >= opCount)
                throw std::invalid_argument("invalid write plan");
            // Event-less/latch writes remain conservative. Their absence of an
            // edge list is not a proof of inactivity or a zero enable value.
            if (!guarded[write.operation.index]) guards[write.operation.index] = kGrhSimUnknownActivity;
            guarded[write.operation.index] = 1;
            writes[write.operation.index] = &write;
            writeStateId[write.operation.index] = internState(write.state);
            if (options.honorProvedWriteGuards &&
                (write.enableProof == GrhSimExecutionPlan::Predicate::False ||
                 write.maskNonzeroProof == GrhSimExecutionPlan::Predicate::False)) ++report.provedDisabledWrites;
        }
        for (const auto &state : plan.states)
        {
            internState(state.symbol);
        }

        // Validate flat unit invariant upfront (matches original check for all unguarded ops)
        for (auto id : allOps)
        {
            if (!guarded[id.index])
            {
                const auto kind = graph.opKind(id);
                if (kind == OperationKind::kInstance || kind == OperationKind::kBlackbox)
                    throw std::invalid_argument("activity analysis requires a flat backend unit");
            }
        }

        // Uniform-mask fast path: valIsUniform[v]==1 means either empty (union==0) or single range [0, w, union).
        std::vector<uint64_t> valUnionMask(valueCount, 0);
        std::vector<uint8_t> valIsUniform(valueCount, 1);
        std::vector<GrhSimActivityRanges> valMultiRanges(valueCount);
        std::vector<uint64_t> stateMasksById(stateNames.size(), 0);

        auto rangeSliceOf = [&](uint32_t vIdx, uint32_t begin, uint32_t len, GrhSimActivityRanges &out) {
            out.clear();
            if (valIsUniform[vIdx])
            {
                const uint64_t m = valUnionMask[vIdx];
                if (m == 0) return;
                const uint64_t lo = begin;
                const uint64_t hi = std::min<uint64_t>(valWidths[vIdx], uint64_t(begin) + len);
                if (lo < hi) out.push_back({0, static_cast<uint32_t>(hi - lo), m});
                return;
            }
            for (const auto &r : valMultiRanges[vIdx])
            {
                const uint64_t lo = std::max<uint64_t>(r.begin, begin);
                const uint64_t hi = std::min<uint64_t>(r.end, uint64_t(begin) + len);
                if (lo < hi) append(out, static_cast<uint32_t>(lo - begin), static_cast<uint32_t>(hi - begin), r.mask);
            }
        };

        std::vector<OperationId> queue;
        queue.reserve(allOps.size() / 4 + 256);
        std::size_t qHead = 0;
        const auto enqueue = [&](OperationId id) {
            if (!queued[id.index])
            {
                queue.push_back(id);
                queued[id.index] = 1;
            }
        };
        const auto enqueueValueUsers = [&](ValueId val) {
            for (const auto &user : graph.valueUsers(val)) enqueue(user.operation);
            if (!derivedEventUsers.empty())
            {
                if (auto it = derivedEventUsers.find(val.index); it != derivedEventUsers.end())
                {
                    for (auto depOp : it->second) enqueue(depOp);
                }
            }
        };

        for (const auto &input : plan.inputs)
        {
            const auto it = seeds.inputs.find(input.value);
            const uint32_t vIdx = input.value.index;
            if (vIdx >= valueCount) throw std::out_of_range("input value index out of range");
            const uint32_t w = valWidths[vIdx];
            GrhSimActivityRanges ranges;
            if (it == seeds.inputs.end()) append(ranges, 0, w, kGrhSimUnknownActivity);
            else
            {
                uint32_t end = 0;
                for (const auto &r : it->second)
                {
                    if (r.begin < end || r.begin >= r.end || r.end > w)
                        throw std::invalid_argument("input activity ranges overlap or exceed value width");
                    append(ranges, r.begin, r.end, r.mask);
                    end = r.end;
                }
            }
            if (!preserveBitRanges)
            {
                const auto mask = grhsimActivityInRange(ranges, 0, w);
                valIsUniform[vIdx] = 1;
                valUnionMask[vIdx] = mask;
            }
            else if (ranges.empty())
            {
                valIsUniform[vIdx] = 1;
                valUnionMask[vIdx] = 0;
            }
            else if (ranges.size() == 1 && ranges[0].begin == 0 && ranges[0].end == w)
            {
                valIsUniform[vIdx] = 1;
                valUnionMask[vIdx] = ranges[0].mask;
            }
            else
            {
                uint64_t u = 0;
                for (const auto &r : ranges) u |= r.mask;
                valIsUniform[vIdx] = 0;
                valUnionMask[vIdx] = u;
                valMultiRanges[vIdx] = std::move(ranges);
            }
            if (valUnionMask[vIdx] != 0)
            {
                enqueueValueUsers(input.value);
            }
        }

        // Seed only initially-active root operations (exact least fixed point by monotonicity)
        for (auto id : allOps)
        {
            if (guarded[id.index])
            {
                if (guards[id.index] != 0) enqueue(id);
            }
            else
            {
                const auto kind = graph.opKind(id);
                if (kind == OperationKind::kSystemFunction || kind == OperationKind::kDpicCall ||
                    kind == OperationKind::kSystemTask)
                {
                    enqueue(id);
                }
            }
        }

        GrhSimActivityRanges scratchRanges;
        while (qHead < queue.size())
        {
            const auto id = queue[qHead++];
            queued[id.index] = 0;
            ++report.worklistVisits;
            const auto kind = graph.opKind(id);
            const auto operands = graph.opOperands(id);
            const auto results = graph.opResults(id);
            uint64_t mask = 0;
            if (guarded[id.index])
            {
                mask = guards[id.index];
                for (auto value : derivedEvents[id.index])
                    mask |= valUnionMask[value.index];
                report.eventMasks[id.index] = mask;
                if (const auto *write = writes[id.index])
                {
                    if (options.honorProvedWriteGuards &&
                        (write->enableProof == GrhSimExecutionPlan::Predicate::False ||
                         write->maskNonzeroProof == GrhSimExecutionPlan::Predicate::False)) mask = 0;
                    report.writeMasks[id.index] = mask;
                    const uint32_t sid = writeStateId[id.index];
                    uint64_t &stateMask = stateMasksById[sid];
                    if ((stateMask | mask) != stateMask)
                    {
                        stateMask |= mask;
                        for (auto reader : stateReadersById[sid]) enqueue(reader);
                    }
                }
            }
            else if (kind == OperationKind::kConstant || kind == OperationKind::kRegister ||
                     kind == OperationKind::kLatch || kind == OperationKind::kMemory || kind == OperationKind::kDpicImport) {}
            else
            {
                for (auto v : operands) mask |= valUnionMask[v.index];
                if (const uint32_t sid = opStateId[id.index]; sid != UINT32_MAX) mask |= stateMasksById[sid];
                if (kind == OperationKind::kSystemFunction || kind == OperationKind::kDpicCall ||
                    kind == OperationKind::kSystemTask) mask |= kGrhSimUnknownActivity;
            }

            // Range-preserving plumbing prevents unrelated bits of a boundary
            // bundle from making every slice appear active in every scenario.
            for (auto result : results)
            {
                const uint32_t rIdx = result.index;
                const uint32_t w = valWidths[rIdx];
                bool produceUniform = true;
                uint64_t newUniformMask = mask;

                if (preserveBitRanges && kind == OperationKind::kConcat)
                {
                    produceUniform = false;
                    scratchRanges.clear();
                    uint64_t offset = 0;
                    for (auto it = operands.rbegin(); it != operands.rend(); ++it)
                    {
                        const uint32_t oIdx = it->index;
                        const uint32_t ow = valWidths[oIdx];
                        if (valIsUniform[oIdx])
                        {
                            const uint64_t om = valUnionMask[oIdx];
                            if (om != 0 && offset < w)
                            {
                                append(scratchRanges, static_cast<uint32_t>(offset),
                                       static_cast<uint32_t>(std::min<uint64_t>(w, offset + ow)), om);
                            }
                        }
                        else
                        {
                            for (const auto &r : valMultiRanges[oIdx])
                            {
                                if (offset + r.begin < w)
                                    append(scratchRanges, static_cast<uint32_t>(offset + r.begin),
                                           static_cast<uint32_t>(std::min<uint64_t>(w, offset + r.end)), r.mask);
                            }
                        }
                        offset += ow;
                    }
                }
                else if (preserveBitRanges && kind == OperationKind::kSliceStatic && operands.size() == 1)
                {
                    int64_t start = -1;
                    if (const auto *a = graph.opAttr(id, "sliceStart"))
                    {
                        if (const auto *p = std::get_if<int64_t>(a)) start = *p;
                    }
                    if (start >= 0 && uint64_t(start) <= std::numeric_limits<uint32_t>::max())
                    {
                        const uint32_t sIdx = operands[0].index;
                        if (valIsUniform[sIdx] && uint64_t(start) + w <= valWidths[sIdx])
                        {
                            newUniformMask = valUnionMask[sIdx];
                        }
                        else
                        {
                            produceUniform = false;
                            rangeSliceOf(sIdx, static_cast<uint32_t>(start), w, scratchRanges);
                        }
                    }
                }
                else if (preserveBitRanges && (kind == OperationKind::kAssign || kind == OperationKind::kNot) &&
                         operands.size() == 1 && w == valWidths[operands[0].index])
                {
                    const uint32_t sIdx = operands[0].index;
                    if (valIsUniform[sIdx])
                    {
                        newUniformMask = valUnionMask[sIdx];
                    }
                    else
                    {
                        produceUniform = false;
                        scratchRanges = valMultiRanges[sIdx];
                    }
                }

                if (!produceUniform)
                {
                    if (scratchRanges.empty())
                    {
                        produceUniform = true;
                        newUniformMask = 0;
                    }
                    else if (scratchRanges.size() == 1 && scratchRanges[0].begin == 0 && scratchRanges[0].end == w)
                    {
                        produceUniform = true;
                        newUniformMask = scratchRanges[0].mask;
                    }
                }

                bool changed = false;
                if (produceUniform)
                {
                    if (!valIsUniform[rIdx] || valUnionMask[rIdx] != newUniformMask)
                    {
                        valIsUniform[rIdx] = 1;
                        valUnionMask[rIdx] = newUniformMask;
                        valMultiRanges[rIdx].clear();
                        changed = true;
                    }
                }
                else
                {
                    if (valIsUniform[rIdx] || scratchRanges != valMultiRanges[rIdx])
                    {
                        uint64_t u = 0;
                        for (const auto &r : scratchRanges) u |= r.mask;
                        valIsUniform[rIdx] = 0;
                        valUnionMask[rIdx] = u;
                        valMultiRanges[rIdx] = scratchRanges;
                        changed = true;
                    }
                }
                if (changed)
                {
                    enqueueValueUsers(result);
                }
            }
            if (kind == OperationKind::kSliceStatic && !results.empty())
                mask = valUnionMask[results[0].index];
            report.operationMasks[id.index] = mask;
        }

        // Materialize report.values and report.stateMasks
        for (auto id : allValues)
        {
            const uint32_t vIdx = id.index;
            if (valIsUniform[vIdx])
            {
                if (valUnionMask[vIdx] != 0)
                {
                    report.values[vIdx].push_back({0, valWidths[vIdx], valUnionMask[vIdx]});
                }
            }
            else
            {
                report.values[vIdx] = std::move(valMultiRanges[vIdx]);
            }
        }
        for (std::size_t sid = 0; sid < stateNames.size(); ++sid)
        {
            report.stateMasks.emplace(std::string(stateNames[sid]), stateMasksById[sid]);
        }

        for (const auto &group : plan.groups)
            report.computeGroupMasks.resize(std::max(report.computeGroupMasks.size(), group.activeId + 1));
        const auto activate = [&](uint32_t target, uint64_t mask) {
            if (target >= report.computeGroupMasks.size()) throw std::invalid_argument("invalid activation target");
            report.computeGroupMasks[target] |= mask;
        };
        for (const auto &input : plan.inputs)
        {
            std::map<uint32_t, uint64_t> selected;
            const uint32_t vIdx = input.value.index;
            const uint32_t iw = valWidths[vIdx];
            for (const auto &bits : input.bitMasks)
            {
                auto &mask = selected[bits.target];
                uint64_t word = bits.mask;
                while (word)
                {
                    const auto bit = std::countr_zero(word);
                    const uint64_t pos = bits.word * UINT64_C(64) + bit;
                    if (pos < iw)
                        mask |= grhsimActivityInRange(report.values[vIdx], static_cast<uint32_t>(pos), static_cast<uint32_t>(pos + 1));
                    word &= word - 1;
                }
            }
            for (auto target : input.targets)
                activate(target, selected.contains(target) ? selected.at(target) : valUnionMask[vIdx]);
        }
        for (const auto &boundary : plan.boundaries)
            for (auto target : boundary.targets)
                activate(target, valUnionMask[boundary.value.index]);
        for (const auto &state : plan.states)
        {
            const uint32_t sid = stateIdByName.at(state.symbol);
            const uint64_t sm = stateMasksById[sid];
            for (auto target : state.targets) activate(target, sm);
        }
        for (const auto &events : derivedEvents) for (auto value : events)
            report.derivedEventReferencesWithUnknown += (valUnionMask[value.index] & kGrhSimUnknownActivity) != 0;
        return report;
    }
}
