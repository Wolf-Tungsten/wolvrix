#include "state-cut.hpp"
#include "transform/grhsim-partition/partition.hpp"

#include "../grhsim-event-session.hpp"
#include "../grhsim-stats.hpp"
#include "demand.hpp"
#include "effect-census.hpp"
#include "event-census.hpp"
#include "structure-phases.hpp"
#include "structure.hpp"
#include "verify-events.hpp"
#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/decode.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-partition/skeleton.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "slang/text/Json.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;

constexpr std::size_t stateCutFixedCost = 160;

enum class Step { Decode, Cones, Coarsen, Partition, Duplicate, Order, Verify, VerifyEvents, Stats, Local, Shape, VerifyPlan, Skeleton };

constexpr std::pair<std::string_view, Step> steps[] = {
    {"grhsim-partition-decode", Step::Decode},
    {"grhsim-partition-cones", Step::Cones}, {"grhsim-partition-coarsen", Step::Coarsen},
    {"grhsim-partition-merge", Step::Partition}, {"grhsim-partition-duplicate", Step::Duplicate},
    {"grhsim-partition-order", Step::Order}, {"grhsim-partition-verify", Step::Verify},
    {"grhsim-partition-verify-events", Step::VerifyEvents},
    {"grhsim-partition-local", Step::Local},
    {"grhsim-partition-shape", Step::Shape}, {"grhsim-partition-verify-plan", Step::VerifyPlan},
    {"grhsim-partition-skeleton", Step::Skeleton},
};

struct ShapeOptions {
    emit::ComputeDispatch dispatch = emit::ComputeDispatch::Switch;
    std::size_t maxFunctionOps = 64;
    std::optional<std::size_t> segmentMaxOps;
    bool dynamicCounts = false;
    bool preciseRoundContinuation = false;
    bool activityWordRegisters = emit::defaultActivityWordRegisters;
    bool elidePerfCounters = emit::defaultElidePerfCounters;
    std::optional<bool> segmentLargeSupernodes;
    bool sampleState = false;
    bool backdoor = false;
};

struct Options {
    Step step;
    std::size_t threads = 1;
    std::optional<PartitionMode> partitionMode;
    std::optional<std::size_t> simThreads, cacheGroups, groupCores;
    std::size_t clusterCopies = 0;
    bool stateCut = false;
    std::optional<ThreadsDpi> threadsDpi;
    std::optional<std::size_t> capacity;
    bool unboundedSameSource = false;
    bool exactWakeSources = false;
    bool sameSourceAdjacent = false;
    bool topoMinCut = false;
    bool inlineCapacity = false;
    bool expressionCapacity = false;
    bool unboundedWrites = false;
    bool sameActivity = false;
    bool activityReservePrivate = false;
    bool splitActivity = false;
    bool splitSharedCensus = false;
    std::optional<double> splitSharedBudget;
    std::size_t splitActivityMinMembers = defaultSplitActivityMinMembers;
    std::optional<std::size_t> boundaryCost;
    std::size_t wakeCost = defaultWakeCost;
    std::optional<std::size_t> fixedCost;
    std::optional<std::string> legacyFixedCost;
    DuplicateOptions duplication;
    LocalOptions local;
    ShapeOptions shape;
    SkeletonOptions skeleton;
    bool inMemory = false;
    bool crossNodeValues = false;
    bool activityDrivenOutputs = false;
    std::string top;
    std::filesystem::path checkpoint;
    std::filesystem::path statsOutput;
    std::filesystem::path structureOutput;
    std::filesystem::path eventCensusOutput;
    std::filesystem::path effectCensusOutput;
    bool eventCensusOnly = false;
    bool eventCensusCanonicalRoots = false;
    std::size_t eventDiagnosticLimit = std::numeric_limits<std::size_t>::max();
    std::size_t structureDepth = 4;
    std::string structureRetainedInstance;
    std::filesystem::path decisionsOutput;
    std::filesystem::path partitionProfile;
    std::filesystem::path semanticOwnershipOutput;
    std::optional<bool> eventContract;
    bool requirePublicationSaving = false;
};

struct SessionEffectCensus {
    std::filesystem::path path;
    EffectCensusSnapshot snapshot;
};

bool parseNonnegative(std::string_view value, std::size_t& output,
                      std::size_t maximum = static_cast<std::size_t>(INT64_MAX));

void writeEventStats(std::ostream& output, const Graph& graph, const Schedule& schedule)
{
    const auto gateLess = [](const Gate& left, const Gate& right) {
        return std::ranges::lexicographical_compare(left, right, {}, &OperationId::index, &OperationId::index);
    };
    std::map<Gate, std::size_t, decltype(gateLess)> gates;
    std::size_t top = 0, empty = 0, effects = 0, absorbed = 0;
    for (const auto& node : schedule.nodes) {
        const auto& event = node.snEvent.value();
        top += event.kind == EventKind::Top;
        empty += event.kind == EventKind::Empty;
        if (event.kind == EventKind::Gate)
            ++gates[event.detectors];
        std::size_t effectOps = 0;
        for (const auto op : node.members) {
            const auto kind = graph.opKind(op);
            effectOps += isWrite(kind) || isCall(kind) ||
                         (kind == dialect::grhsim::op::systemFunction &&
                          operationEffect(graph, op) == OpEffect::External);
        }
        effects += effectOps != 0;
        if (node.kind == NodeKind::Write)
            absorbed += node.members.size() - effectOps;
    }
    const auto stateReads = std::ranges::count_if(schedule.states, [](const State& state) {
        return !state.readers.empty();
    });
    const auto nba = std::accumulate(schedule.states.begin(), schedule.states.end(), std::size_t{0},
                                     [](std::size_t count, const State& state) { return count + state.nba.size(); });
    std::vector<decltype(gates)::const_iterator> ranked;
    for (auto gate = gates.cbegin(); gate != gates.cend(); ++gate)
        ranked.push_back(gate);
    std::ranges::stable_sort(ranked, std::greater{}, [](auto gate) { return gate->second; });

    output << ",\n  \"event_two_layer\": {\n    \"effect_nodes\": " << effects
           << ",\n    \"expression_nodes\": " << schedule.nodes.size() - effects
           << ",\n    \"absorbed_operations\": " << absorbed << ",\n    \"peeled_writers\": " << nba
           << ",\n    \"state_read_values\": " << stateReads
           << ",\n    \"top_nodes\": " << top << ",\n    \"empty_nodes\": " << empty
           << ",\n    \"distinct_gate_events\": " << gates.size() << ",\n    \"top_gate_events\": ";
    slang::JsonWriter events;
    events.startArray();
    for (const auto entry : ranked | std::views::take(10)) {
        events.startObject();
        events.writeProperty("nodes");
        events.writeValue(static_cast<uint64_t>(entry->second));
        events.writeProperty("event");
        events.startArray();
        for (const auto detector : entry->first) {
            const auto edge = readAttribute<std::string>(graph, detector, "edge").value();
            const auto root = canonicalCopyRoot(graph, graph.opOperands(detector).front());
            events.writeValue(edge + " " + graph.valueDisplayName(root));
        }
        events.endArray();
        events.endObject();
    }
    events.endArray();
    output << events.view() << "\n  }";
}

void writeEventContractionStats(std::ostream& output, const EventContractionMetrics& metrics)
{
    const auto writePass = [&](std::string_view name, const EventContractionPassMetrics& pass) {
        output << "\n    \"" << name << "\": {\"attempted\": " << pass.attempted
               << ", \"accepted\": " << pass.accepted
               << ", \"same_event\": " << pass.sameEvent
               << ", \"finite_widening\": " << pass.finiteWidening
               << ", \"accepted_top\": " << pass.acceptedTop
               << ", \"rule1\": " << pass.rule1
               << ", \"rule2_readers\": " << pass.rule2Readers
               << ", \"rule2_upstream\": " << pass.rule2Upstream
               << ", \"cycles\": " << pass.cycles
               << ", \"cycle_budget\": " << pass.cycleBudget
               << ", \"top_widening\": " << pass.topWidening
               << ", \"cost\": " << pass.cost << '}';
    };
    output << ",\n  \"event_contraction\": {";
    writePass("mergeOut1", metrics.mergeOut1);
    output << ',';
    writePass("mergeIn1", metrics.mergeIn1);
    output << ',';
    writePass("mergeSiblings", metrics.mergeSiblings);
    output << ",\n    \"semantic_nodes\": " << metrics.semanticNodes
           << ", \"supernodes\": " << metrics.supernodes
           << ", \"seconds\": " << metrics.seconds
           << ", \"baseline_peak_rss_kib\": " << metrics.baselinePeakRssKiB
           << ", \"peak_rss_kib\": " << metrics.peakRssKiB
           << "\n  }";
}

// Estimate the exposed part of each remote wait in the initial schedule.
// One task edge may carry several values. Credit each producer at most once
// per wait and report candidates individually, never a sum of their costs.
void writeRemoteProducers(std::ostream& output, const Schedule& schedule, const MTaskSchedule& plan) {
    const auto cores = schedule.simThreads / schedule.cacheGroups;
    std::vector<std::vector<std::size_t>> lanes(plan.simThreads);
    std::vector<std::size_t> owner(schedule.nodes.size());
    std::vector<uint64_t> finish(plan.tasks.size()), available(plan.simThreads);
    std::vector<std::vector<std::size_t>> blockers(plan.tasks.size());
    for (const auto& task : plan.tasks) {
        auto& start = available[task.thread];
        auto ready = start;
        for (const auto& wait : task.waits) {
            const auto id = lanes[wait.thread].at(wait.step - 1);
            if (wait.thread / cores != task.thread / cores && finish[id] > start)
                blockers[task.id].push_back(id);
            ready = std::max(ready, finish[id]);
        }
        start = finish[task.id] = ready + task.cost;
        lanes[task.thread].push_back(task.id);
        for (auto u : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            owner[u] = task.id;
    }
    std::vector<std::pair<NodeId, std::size_t>> hits;
    for (const auto& row : schedule.boundaries) {
        if (row.producer == noNode) continue;
        const auto source = owner[row.producer];
        for (auto reader : row.consumers) {
            const auto dest = owner[reader];
            if (std::ranges::find(blockers[dest], source) != blockers[dest].end())
                hits.emplace_back(row.producer, dest);
        }
    }
    std::ranges::sort(hits);
    hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
    std::vector<std::size_t> counts(owner.size());
    std::vector<NodeId> ranked;
    for (const auto& hit : hits)
        if (!counts[hit.first]++) ranked.push_back(hit.first);
    const auto n = std::min<std::size_t>(8, ranked.size());
    std::ranges::partial_sort(ranked, ranked.begin() + n, [&](auto a, auto b) {
        return counts[a] == counts[b] ? a < b : counts[a] > counts[b];
    });
    output << ",\n  \"cross_group_raw_blockers\": [";
    for (std::size_t i = 0; i < n; ++i) {
        const auto u = ranked[i];
        output << (i ? ", " : "") << "{\"producer\": " << u << ", \"task\": " << owner[u]
               << ", \"members\": " << schedule.nodes[u].members.size()
               << ", \"exposed_waits\": " << counts[u] << "}";
    }
    output << "]";
}

void writeStats(const std::filesystem::path& path, const Graph& graph, const Schedule& schedule, const Stats& stats,
                bool crossNodeValues)
{
    if (!path.parent_path().empty())
        std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path);
    output.imbue(std::locale::classic());
    output << std::setprecision(17)
           << "{\n  \"version\": \"" << statsVersion << "\","
           << "\n  \"capacity\": " << schedule.capacity << ",\n  \"epsilon\": " << schedule.epsilon
           << ",\n  \"e\": " << stats.edges
           << ",\n  \"node_count\": " << schedule.nodes.size()
           << ",\n  \"combinational_nodes\": " << stats.combinational
           << ",\n  \"write_nodes\": " << stats.writes << ",\n  \"call_nodes\": " << stats.calls
           << ",\n  \"nba_states\": " << stats.nbaStates
           << ",\n  \"write_groups\": " << stats.writeGroups
           << ",\n  \"grouped_writes\": " << stats.groupedWrites
           << ",\n  \"write_group_nodes\": " << stats.writeGroupNodes
           << ",\n  \"mixed_group_writes\": " << stats.mixedGroupWrites
           << ",\n  \"singleton_group_writes\": " << stats.singletonGroupWrites
           << ",\n  \"nba_group_writes\": " << stats.nbaGroupWrites;
    if (schedule.partitionMode == PartitionMode::EventTwoLayer) {
        uint64_t cost = 0;
        for (auto node : schedule.compute) cost += computeNodeCost(graph, schedule.nodes[node]);
        output << ",\n  \"compute_cost\": " << cost;
    }
    if (const auto& cut = schedule.stateCut) {
        output << ",\n  \"state_cut\": {\"slices\": " << cut->sliceCount()
               << ", \"copies\": " << cut->copies << ", \"exports\": " << cut->exports
               << ", \"remote_bits\": " << cut->remoteBits << ", \"cross_group_bits\": " << cut->crossGroupBits
               << ", \"fixed_cost\": " << schedule.fixedCost << ", \"closure\": [";
        for (std::size_t a = 0; a < cut->closure.size(); ++a) output << (a ? ", " : "") << cut->closure[a];
        output << "]}";
    }
    if (const auto& plan = schedule.mtasks) {
        const auto cores = schedule.simThreads / schedule.cacheGroups;
        std::size_t remote = 0;
        std::vector<std::size_t> home(schedule.nodes.size());
        for (const auto& task : plan->tasks) {
            for (const auto& wait : task.waits)
                remote += task.thread / cores != wait.thread / cores;
            for (auto i = task.slotBegin; i < task.slotBegin + task.slotCount; ++i)
                home[schedule.compute[i]] = task.thread / cores;
        }
        std::size_t war = 0, raw = 0;
        for (const auto& state : schedule.states)
            for (auto reader : state.readers)
                for (auto writer : state.writers)
                    war += home[reader] != home[writer];
        for (const auto& row : schedule.boundaries)
            if (row.producer != noNode)
                for (auto reader : row.consumers)
                    raw += home[row.producer] != home[reader];
        std::size_t nbaStates = 0, nbaWriters = 0;
        for (const auto& state : schedule.states) {
            if (!state.nba.empty()) {
                ++nbaStates;
                nbaWriters += state.nba.size();
            }
        }
        uint64_t maxBLevel = 0;
        std::size_t topTasks = 0;
        for (const auto& task : plan->tasks) {
            maxBLevel = std::max(maxBLevel, task.bLevel);
            topTasks += task.hasTop;
        }
        output << ",\n  \"cross_group_war_pairs\": " << war << ", \"cross_group_raw_pairs\": " << raw;
        output << ",\n  \"cache_groups\": " << schedule.cacheGroups
               << ", \"group_cores\": " << cores << ", \"cross_group_waits\": " << remote;
        if (schedule.cacheGroups > 1) writeRemoteProducers(output, schedule, *plan);
        output << ",\n  \"mtask_schedule\": {\"sim_threads\": " << plan->simThreads
               << ", \"placement_mode\": \"" << placementModeName(plan->placementMode) << "\""
               << ", \"tasks\": " << plan->tasks.size() << ", \"total_cost\": " << plan->totalCost
               << ", \"critical_path_cost\": " << plan->criticalPathCost
               << ", \"parallelism\": " << (plan->criticalPathCost ?
                      static_cast<double>(plan->totalCost) / plan->criticalPathCost : 0.0)
               << ", \"max_thread_cost\": " << plan->maxThreadCost
               << ", \"dag_edges\": " << plan->dagEdges
               << ", \"cross_thread_waits\": " << plan->crossThreadWaits
               << ", \"cross_ccd_waits\": " << remote
               << ", \"top_tasks\": " << topTasks
               << ", \"selective_nba_states\": " << nbaStates
               << ", \"selective_nba_writers\": " << nbaWriters
               << ", \"max_b_level\": " << maxBLevel
               << ", \"freeze_schedule\": " << (plan->freezeSchedule ? "true" : "false");
        if (!plan->spanAudit.empty()) {
            output << ", \"span_audit\": [";
            for (std::size_t i = 0; i < plan->spanAudit.size(); ++i) {
                const auto& st = plan->spanAudit[i];
                if (i) output << ", ";
                output << "{\"stage\": \"" << st.name << "\""
                       << ", \"nodes\": " << st.nodes
                       << ", \"edges\": " << st.edges
                       << ", \"static_work\": " << st.staticWork
                       << ", \"static_span\": " << st.staticSpan
                       << ", \"calibrated_work\": " << st.calibratedWork
                       << ", \"calibrated_span\": " << st.calibratedSpan
                       << ", \"scenario_mean_span\": " << st.scenarioMeanSpan
                       << ", \"scenario_p95_span\": " << st.scenarioP95Span
                       << ", \"depth\": " << st.depth << "}";
            }
            output << "]";
        }
        output << "}";
    }
    if (!schedule.decodeFamilies.empty()) {
        std::size_t comparisons = 0;
        for (const auto& family : schedule.decodeFamilies)
            comparisons += family.rows.size();
        output << ",\n  \"decode_families\": " << schedule.decodeFamilies.size()
               << ",\n  \"decode_comparisons\": " << comparisons;
    }
    std::size_t published = 0;
    std::size_t count = 0;
    for (const auto& boundary : schedule.boundaries) {
        if (boundary.producer != noNode) {
            ++published;
            count += !boundary.consumers.empty();
        }
    }
    output << ",\n  \"published_values\": " << published;
    if (crossNodeValues || schedule.partitionMode == PartitionMode::EventTwoLayer)
        output << ",\n  \"cross_node_values\": " << count;
    if (schedule.partitionMode == PartitionMode::EventTwoLayer && schedule.epsilon > 0)
        output << ",\n  \"event_write_copies\": " << schedule.copies.size();
    if (const auto& metrics = schedule.duplicateMetrics) {
        const auto writeCensus = [&](std::string_view name, const DuplicateCensus& census) {
            output << "\n    \"" << name << "\": {\"node_count\": " << census.nodes
                   << ", \"e\": " << census.edges << ", \"published_values\": " << census.publishedValues
                   << '}';
        };
        output << ",\n  \"duplication\": {";
        writeCensus("before", metrics->before);
        output << ',';
        writeCensus("after", metrics->after);
        output << ",\n    \"added_operations\": " << metrics->addedOperations
               << ",\n    \"removed_nodes\": " << metrics->removedNodes
               << ",\n    \"absorbed_consumers\": " << metrics->absorbedConsumers
               << ",\n    \"scratch_bytes\": " << metrics->scratchBytes
               << "\n  }";
    }
    const auto writeSizes = [&](std::string_view name, const auto& sizes) {
        output << ",\n  \"" << name << "\": {";
        bool first = true;
        for (const auto& [size, count] : sizes) {
            if (!first)
                output << ',';
            output << "\n    \"" << size << "\": " << count;
            first = false;
        }
        output << (first ? "" : "\n  ") << '}';
    };
    writeSizes("size_distribution", stats.sizes);
    writeSizes("write_size_distribution", stats.writeSizes);
    if (schedule.partitionMode == PartitionMode::EventTwoLayer)
        writeEventStats(output, graph, schedule);
    if (const auto& contraction = schedule.partitionMetrics.eventContraction)
        writeEventContractionStats(output, *contraction);
    if (const auto& packing = schedule.partitionMetrics.eventPacking) {
        output << ",\n  \"event_packing\": {\"clusters\": " << packing->clusters
               << ", \"boxes\": " << packing->boxes
               << ", \"oversized_clusters\": " << packing->oversizedClusters
               << ", \"b2_seconds\": " << packing->b2Seconds
               << ", \"b3_seconds\": " << packing->b3Seconds
               << ", \"b2_peak_rss_kib\": " << packing->b2PeakRssKiB
               << ", \"b3_peak_rss_kib\": " << packing->b3PeakRssKiB;
        if (packing->structuralWakeCost)
            output << ", \"structural_wake_cost\": true"
                   << ", \"mixed_candidates\": " << packing->mixedCandidates
                   << ", \"mixed_upstream\": " << packing->mixedUpstream
                   << ", \"mixed_boxes\": " << packing->mixedBoxes;
        if (const auto& savings = packing->savings) {
            const auto writeCuts = [&](std::string_view name, const EventPackingCuts& cuts) {
                output << ", \"" << name << "\": {\"boxes\": " << cuts.boxes
                       << ", \"multi_cluster_boxes\": " << cuts.multiClusterBoxes
                       << ", \"zero_saving_boxes\": " << cuts.zeroSavingBoxes
                       << ", \"internalized_values\": " << cuts.internalizedValues << '}';
            };
            output << ", \"publication_saving\": {\"cluster_publications\": " << savings->clusterPublications
                   << ", \"rejected_intervals\": " << savings->rejectedIntervals;
            writeCuts("unrestricted", savings->unrestricted);
            writeCuts("selected", savings->selected);
            output << '}';
        }
        output << '}';
    }
    if (const auto& guide = schedule.partitionMetrics.eventGuide) {
        output << ",\n  \"event_guide\": {\"samples\": " << guide->samples
               << ", \"operations\": " << guide->operations
               << ", \"raw_need_hits\": " << guide->rawNeedHits
               << ", \"folded_need_hits\": " << guide->foldedNeedHits
               << ", \"box_executed_ops\": " << guide->boxExecutedOps
               << ", \"cross_box_notifications\": " << guide->crossBoxNotifications << '}';
    }
    output << "\n}\n";
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write stage-two statistics to " + path.string());
}

class PartitionPass final : public Pass {
public:
    PartitionPass(std::string_view name, Options options)
        : Pass(std::string(name), std::string(name)), options_(std::move(options))
    {
    }

    PassResult run() override
    {
        PassResult result;
        try {
            if (options_.step == Step::Decode) {
                annotateDecoders(result);
                return result;
            }
            auto& source = selectGraph();
            const auto workspaceKey = event_staged::demandKey(source);
            if (options_.step == Step::Cones) {
                eraseSessionValue(workspaceKey);
                eraseSessionValue(event_staged::planSessionKey(source));
                if (options_.inMemory && options_.partitionMode == PartitionMode::EventTwoLayer && demandEnabled()) {
                    setSessionValue(workspaceKey, event_staged::DemandWorkspace{
                        design().instanceId(), design().revision(), std::shared_ptr<Design>(new Design(design().clone()))}, "grhsim.partition.demand");
                }
            }
            auto* workspace = getSessionValue<event_staged::DemandWorkspace>(workspaceKey);
            auto& graph = workspace ? workspace->graph(source) : source;
            if (graph.metadata(simplify::importMetadata) != AttributeValue(true) ||
                graph.metadata("grhsim.model") != AttributeValue(std::string("event-staged"))) {
                if (options_.step == Step::VerifyPlan)
                    throw std::invalid_argument("Stage three requires an imported event-staged graph");
                throw std::invalid_argument("Stage two requires an imported event-staged graph " + graph.symbol());
            }
            if (options_.step == Step::Local) {
                runLocal(graph, result);
                return result;
            }
            if (options_.step == Step::Shape) {
                runShape(graph, result);
                return result;
            }
            if (options_.step == Step::VerifyPlan) {
                runVerifyPlan(graph, result);
                return result;
            }
            if (options_.step == Step::Skeleton) {
                runSkeleton(graph);
                return result;
            }
            if (options_.inMemory && !session())
                throw std::invalid_argument("Stage two requires a session for -in-memory");
            const auto key = scheduleSessionKey(graph);
            if (options_.step == Step::VerifyEvents) {
                auto* cached = options_.inMemory ? getSessionValue<SessionSchedule>(key) : nullptr;
                if (options_.inMemory && (!cached || !cached->matches(graph)))
                    throw std::invalid_argument("Run stage-two order on the current graph in this session first");
                auto serialized = cached ? Schedule{} : readSchedule(graph);
                const auto& schedule = cached ? cached->schedule : serialized;
                verifyStageTwo(graph, schedule, cached, ScheduleCheck::Events, result);
                return result;
            }
            const guide::Model emptyModel;
            auto* sessionModel = getSessionValue<guide::Model>(guide::modelSessionKey(graph));
            const auto& guideModel = sessionModel ? *sessionModel : emptyModel;
            // With -guide-use=placement-only, preserve 100% of v0.5.0's lean structural
            // Stage-2 packing (fixedCost=96/160, co-enabled bundling, orderSimilarBoxes)
            // while feeding full BoolDiff + K=96 scenarios into 64T placement & scheduling!
            const auto structuralModel = guideModel.forStructuralPacking();
            if (options_.step == Step::Cones) {
                Schedule schedule;
                schedule.partitionMode = options_.partitionMode.value_or(PartitionMode::Legacy);
                configureThreads(schedule, schedule.partitionMode);
                schedule.capacity = options_.capacity.value_or(
                    schedule.partitionMode == PartitionMode::EventTwoLayer ? 1 : defaultCapacity);
                schedule.eventContract = options_.eventContract.value_or(
                    schedule.partitionMode == PartitionMode::EventTwoLayer && schedule.capacity > 1);
                checkEventConfiguration(schedule.partitionMode, schedule.capacity, schedule.eventContract,
                                        options_.activityDrivenOutputs);
                if (options_.inMemory && schedule.partitionMode == PartitionMode::EventTwoLayer)
                    schedule.demand = planDemand(graph);
                schedule.cones = classifyCones(graph, options_.threads, options_.activityDrivenOutputs, structuralModel,
                                               schedule.partitionMode == PartitionMode::EventTwoLayer);
                eraseSessionValue(key);
                if (options_.inMemory) {
                    eraseSessionValue(key + "/effect-census");
                    graph.eraseMetadata(checkpointMetadata);
                    setSessionValue(key, SessionSchedule{graph.owner().instanceId(), graph.id(),
                                    graph.owner().revision(), std::move(schedule)}, "grhsim.partition.schedule");
                } else {
                    publishSchedule(graph, schedule);
                }
                result.changed = true;
                return result;
            }
            auto* cached = options_.inMemory ? getSessionValue<SessionSchedule>(key) : nullptr;
            if (options_.inMemory && (!cached || !cached->matches(graph)))
                throw std::invalid_argument("Run stage-two cones on the current graph in this session first");
            auto serialized = cached ? Schedule{} : readSchedule(graph);
            auto& schedule = cached ? cached->schedule : serialized;
            if (cached && options_.step != Step::Stats && options_.step != Step::Verify)
                cached->verified = false;
            switch (options_.step) {
                case Step::Coarsen:
                    coarsenGraph(graph, schedule, options_.threads, structuralModel);
                    break;
                case Step::Partition: {
                    const auto previousMode = schedule.partitionMode;
                    const auto mode = options_.partitionMode.value_or(previousMode);
                    const auto defaultModeCapacity = mode == PartitionMode::EventTwoLayer
                        ? 1 : defaultCapacity;
                    const auto capacity = options_.capacity.value_or(
                        mode == previousMode ? schedule.capacity : defaultModeCapacity);
                    const auto eventContract = options_.eventContract.value_or(
                        mode == previousMode && capacity == schedule.capacity
                            ? schedule.eventContract : mode == PartitionMode::EventTwoLayer && capacity > 1);
                    checkEventConfiguration(mode, capacity, eventContract, schedule.cones.activityDrivenOutputs);
                    configureThreads(schedule, mode);
                    if (options_.duplication.epsilon > 0 &&
                        (mode != PartitionMode::EventTwoLayer || structuralModel.sampleCount()))
                        throw std::invalid_argument("Stage-two merge -epsilon requires zero-sample event-two-layer");
                    if (mode != previousMode) {
                        schedule.copies.clear();
                        schedule.epsilon = 0;
                    }
                    if (!options_.semanticOwnershipOutput.empty() && mode != PartitionMode::EventTwoLayer)
                        throw std::invalid_argument("-semantic-ownership-output requires -partition-mode=event-two-layer");
                    if (!options_.partitionProfile.empty() &&
                        mode != PartitionMode::Adjacent && mode != PartitionMode::Graph)
                        throw std::invalid_argument("Stage-two partition profiles require adjacent or graph mode");
                    const bool legacy = mode == PartitionMode::Legacy;
                    auto defaultCost = legacy ? defaultFixedCost : costPartitionFixedCost;
                    // Amortize dispatch over larger boxes when the exact wake
                    // sets are available. Keep more independent work for MT.
                    if (eventContract && options_.exactWakeSources && options_.sameActivity && !structuralModel.sampleCount())
                        defaultCost = schedule.simThreads == 1 ? serialEventFixedCost : parallelEventFixedCost;
                    auto fixedCost = options_.fixedCost.value_or(defaultCost);
                    if (legacy && options_.legacyFixedCost &&
                        !parseNonnegative(*options_.legacyFixedCost, fixedCost))
                        throw std::invalid_argument("Invalid GRHSIM_PARTITION_FIXED_COST: " + *options_.legacyFixedCost);
                    const bool outputPhaseLocal = mode == PartitionMode::EventTwoLayer;
                    if (schedule.cones.outputPhaseLocal != outputPhaseLocal) {
                        schedule.cones = classifyCones(graph, options_.threads, schedule.cones.activityDrivenOutputs,
                                                       structuralModel, outputPhaseLocal);
                        coarsenGraph(graph, schedule, options_.threads, structuralModel);
                    }
                    schedule.partitionMode = mode;
                    schedule.capacity = capacity;
                    schedule.eventContract = eventContract;
                    schedule.requirePublicationSaving = options_.requirePublicationSaving;
                    schedule.unboundedSameSource = options_.unboundedSameSource;
                    schedule.exactWakeSources = options_.exactWakeSources;
                    schedule.sameSourceAdjacent = options_.sameSourceAdjacent;
                    schedule.topoMinCut = options_.topoMinCut;
                    schedule.inlineCapacity = options_.inlineCapacity;
                    schedule.expressionCapacity = options_.expressionCapacity;
                    schedule.unboundedWrites = options_.unboundedWrites;
                    schedule.sameActivity = options_.sameActivity;
                    schedule.activityReservePrivate = options_.activityReservePrivate;
                    schedule.splitActivity = options_.splitActivity;
                    schedule.splitActivityMinMembers = options_.splitActivityMinMembers;
                    schedule.boundaryCost = options_.boundaryCost.value_or(
                        legacy ? defaultBoundaryCost : costPartitionBoundaryCost);
                    schedule.wakeCost = options_.wakeCost;
                    schedule.fixedCost = fixedCost;
                    std::ifstream profile;
                    if (!options_.partitionProfile.empty()) {
                        profile.open(options_.partitionProfile);
                        if (!profile)
                            throw std::runtime_error("Cannot read stage-two partition profile " +
                                                     options_.partitionProfile.string());
                    }
                    if (options_.splitSharedBudget && profile.is_open())
                        throw std::invalid_argument("Stage-two shared value splitting requires a partition without a partition-frequency profile");
                    if (schedule.partitionMode != PartitionMode::Semantic &&
                        schedule.partitionMode != PartitionMode::EventTwoLayer &&
                        (options_.splitSharedBudget || options_.splitSharedCensus)) {
                        const auto split = splitSharedValues(graph, schedule, options_.splitSharedBudget, sessionModel, keepDeclaredSymbols());
                        const auto& cones = split.coneSizes;
                        const auto& safe = split.effectSafeConeSizes;
                        info(graph, "partition split shared census: exact_two=" +
                                    std::to_string(std::accumulate(cones.begin(), cones.end(), std::size_t{})) +
                                    " cone_1=" + std::to_string(cones[0]) +
                                    " cone_2_4=" + std::to_string(cones[1]) +
                                    " cone_5_16=" + std::to_string(cones[2]) +
                                    " cone_gt_16=" + std::to_string(cones[3]) +
                                    " effect_safe_1=" + std::to_string(safe[0]) +
                                    " effect_safe_2_4=" + std::to_string(safe[1]) +
                                    " effect_safe_5_16=" + std::to_string(safe[2]) +
                                    " effect_safe_gt_16=" + std::to_string(safe[3]));
                        if (options_.splitSharedBudget)
                            info(graph, "partition split shared: budget_ops=" + std::to_string(split.budgetOperations) +
                                        " split_values=" + std::to_string(split.splitValues) +
                                        " added_operations=" + std::to_string(split.addedOperations) +
                                        " graph_operations_before=" + std::to_string(split.graphOperations) +
                                        " graph_operations_after=" +
                                        std::to_string(split.graphOperations + split.addedOperations));
                    }
                    std::ofstream semanticOwnership;
                    if (!options_.semanticOwnershipOutput.empty()) {
                        const auto parent = options_.semanticOwnershipOutput.parent_path();
                        if (!parent.empty())
                            std::filesystem::create_directories(parent);
                        semanticOwnership.open(options_.semanticOwnershipOutput, std::ios::binary);
                        semanticOwnership.imbue(std::locale::classic());
                        if (!semanticOwnership)
                            throw std::runtime_error("Cannot open semantic ownership output " +
                                                     options_.semanticOwnershipOutput.string());
                    }
                    const auto hierGeom = resolveHierGeometry(schedule.simThreads, schedule.cacheGroups);
                    const bool wantHierStateCut = hierGeom.has_value();
                    const bool wantStateCut = options_.stateCut || wantHierStateCut;
                    if (options_.duplication.epsilon > 0)
                        splitEventWriteData(graph, schedule, options_.duplication.epsilon, options_.threads,
                                            keepDeclaredSymbols(), sessionModel);
                    if (wantStateCut && cached && mode == PartitionMode::EventTwoLayer &&
                        (wantHierStateCut || !structuralModel.sampleCount()) &&
                        !options_.clusterCopies && !semanticOwnership.is_open() && !schedule.stateCut) {
                        cutStateCones(graph, schedule, options_.threads, wantHierStateCut ? sessionModel : nullptr);
                        if (schedule.stateCut && !schedule.stateCut->hierarchical &&
                            !options_.fixedCost && schedule.exactWakeSources && schedule.sameActivity)
                            schedule.fixedCost = stateCutFixedCost;
                    }
                    partitionGraph(graph, schedule, options_.threads, profile.is_open() ? &profile : nullptr,
                                   guideModel, semanticOwnership.is_open() ? &semanticOwnership : nullptr,
                                   keepDeclaredSymbols());
                    if (options_.clusterCopies && !semanticOwnership.is_open() && !structuralModel.sampleCount()) {
                        const auto added = replicateClusterInputs(graph, schedule, options_.threads,
                                                                  options_.clusterCopies, keepDeclaredSymbols());
                        if (added) {
                            partitionGraph(graph, schedule, options_.threads, nullptr, guideModel, nullptr,
                                           keepDeclaredSymbols());
                            info(graph, "replicated cluster inputs=" + std::to_string(added));
                        }
                    }
                    if (semanticOwnership.is_open()) {
                        semanticOwnership.close();
                        if (!semanticOwnership)
                            throw std::runtime_error("Cannot write semantic ownership output " +
                                                     options_.semanticOwnershipOutput.string());
                        result.artifacts.push_back(options_.semanticOwnershipOutput.string());
                    }
                    const auto& metrics = schedule.partitionMetrics;
                    if (schedule.partitionMode == PartitionMode::EventTwoLayer) {
                        info(graph, "partition event-two-layer: effects=" + std::to_string(metrics.effectNodes) +
                                    " expressions=" + std::to_string(schedule.nodes.size() - metrics.effectNodes) +
                                    " absorbed=" + std::to_string(metrics.absorbedOperations) +
                                    " nba_writers=" + std::to_string(metrics.peeledWriters));
                        break;
                    }
                    info(graph, "partition wake partition: equal=" + std::to_string(metrics.sourceMerges) +
                                " private=" + std::to_string(metrics.privateMerges) +
                                " beneficial=" + std::to_string(metrics.beneficialMerges) +
                                " units=" + std::to_string(metrics.units) +
                                " operands=" + std::to_string(metrics.dependencyOperands) +
                                " source_bytes=" + std::to_string(metrics.sourceBytes));
                    if (schedule.expressionCapacity)
                        info(graph, "partition expression capacity: candidates=" +
                                    std::to_string(metrics.expressionCandidates) + " credits=" +
                                    std::to_string(metrics.expressionCredits));
                    if (const auto& activity = metrics.sameActivity) {
                        info(graph, "partition same activity: nodes=" + std::to_string(activity->before) +
                                    "->" + std::to_string(activity->after) +
                                    " adjacent_op_pairs=" + std::to_string(activity->adjacentPairs) +
                                    " already_together_op_pairs=" + std::to_string(activity->alreadyTogether) +
                                    " brought_together_op_pairs=" + std::to_string(activity->broughtTogether));
                        info(graph, "partition same activity blocked owner pairs: protected=" +
                                    std::to_string(activity->protectedOwner) +
                                    " mixed_need=" + std::to_string(activity->mixedNeed) +
                                    " effect_interval=" + std::to_string(activity->effectInterval) +
                                    " capacity=" + std::to_string(activity->capacity) +
                                    " alternate_path=" + std::to_string(activity->alternatePath));
                        if (schedule.activityReservePrivate)
                            info(graph, "partition same activity blocked by private reserve: owner_pairs=" +
                                        std::to_string(activity->reservedCapacity));
                    }
                    const auto logSplitActivity = [&](std::string label, const SplitActivityMetrics& split) {
                        info(graph, label + ": nodes=" + std::to_string(split.nodes) +
                                    " positive=" + std::to_string(split.positive) +
                                    " positive_members=" + std::to_string(split.positiveMembers) +
                                    " rejected_cycles=" + std::to_string(split.rejectedCycles) +
                                    " accepted=" + std::to_string(split.accepted) +
                                    " accepted_members=" + std::to_string(split.acceptedMembers) +
                                    " added_nodes=" + std::to_string(split.addedNodes) +
                                    " companion_work_saved=" + std::to_string(split.companionWorkSaved) +
                                    " extra_entries=" + std::to_string(split.extraEntries) +
                                    " extra_transfers=" + std::to_string(split.extraTransfers));
                        std::string histogram;
                        for (const auto [signatures, nodes] : split.signatures) {
                            if (!histogram.empty())
                                histogram += ',';
                            histogram += std::to_string(signatures) + ':' + std::to_string(nodes);
                        }
                        info(graph, label + " signatures: " + histogram);
                    };
                    if (metrics.splitActivityCensus)
                        logSplitActivity("partition activity split after same activity", *metrics.splitActivityCensus);
                    if (metrics.splitActivity)
                        logSplitActivity("partition activity split", *metrics.splitActivity);
                    std::size_t comparisons = 0;
                    for (const auto& family : schedule.decodeFamilies)
                        comparisons += family.rows.size();
                    info(graph, "partition decoder families=" + std::to_string(schedule.decodeFamilies.size()) +
                                " comparisons=" + std::to_string(comparisons));
                    break;
                }
                case Step::Duplicate: {
                    if (schedule.partitionMode == PartitionMode::EventTwoLayer)
                        break;
                    std::ofstream decisions;
                    if (!options_.decisionsOutput.empty()) {
                        decisions.open(options_.decisionsOutput);
                        if (!decisions)
                            throw std::runtime_error("Cannot write stage-two decisions to " +
                                                     options_.decisionsOutput.string());
                    }
                    duplicateGraph(graph, schedule, options_.duplication, options_.threads,
                                   decisions.is_open() ? &decisions : nullptr, guideModel, keepDeclaredSymbols());
                    if (decisions.is_open()) {
                        decisions.close();
                        if (!decisions)
                            throw std::runtime_error("Cannot finish stage-two decisions");
                        result.artifacts.push_back(options_.decisionsOutput.string());
                    }
                    if (const auto& metrics = schedule.duplicateMetrics)
                        info(graph, "partition duplication: removed=" + std::to_string(metrics->removedNodes) +
                                    " added=" + std::to_string(metrics->addedOperations) +
                                    " scratch_bytes=" + std::to_string(metrics->scratchBytes));
                    break;
                }
                case Step::Order: {
                    if (schedule.partitionMode == PartitionMode::EventTwoLayer)
                        break;
                    const auto grouping = orderGraph(graph, schedule, options_.threads, guideModel);
                    info(graph, "partition write grouping: merged_nodes=" + std::to_string(grouping.mergedNodes) +
                                " capacity_splits=" + std::to_string(grouping.capacitySplits) +
                                " dependency_splits=" + std::to_string(grouping.dependencySplits) +
                                " terminal_splits=" + std::to_string(grouping.terminalSplits));
                    if (schedule.partitionMode == PartitionMode::Pack || schedule.partitionMode == PartitionMode::Semantic)
                        break;
                    const auto improvement = optimizeOrderedGraph(graph, schedule, options_.threads, guideModel);
                    info(graph, "partition private cones: moved=" + std::to_string(improvement.privateMembers) +
                                " nodes=" + std::to_string(improvement.initialNodes) + "->" +
                                std::to_string(improvement.privateNodes) + " E=" +
                                std::to_string(improvement.initialEdges) + "->" +
                                std::to_string(improvement.privateEdges));
                    info(graph, "partition coalescing: writes=" + std::to_string(improvement.mergedWrites) +
                                " combinational=" + std::to_string(improvement.mergedCombinational) +
                                " crossed_combinational=" + std::to_string(improvement.crossedCombinational) +
                                " nodes=" + std::to_string(improvement.privateNodes) + "->" +
                                std::to_string(improvement.finalNodes) + " E=" +
                                std::to_string(improvement.privateEdges) + "->" +
                                std::to_string(improvement.finalEdges));
                    info(graph, "partition write wake order: moved_write_nodes=0 blocked_write_nodes=" +
                                std::to_string(improvement.readBeforeWriteNodes) +
                                " blocked_state_wake_edges=" +
                                std::to_string(improvement.readBeforeWriteWakeEdges));
                    break;
                }
                case Step::Verify:
                    verifyStageTwo(graph, schedule, cached, ScheduleCheck::Legacy, result);
                    return result;
                case Step::Stats: {
                    const bool censusOnly = options_.eventCensusOnly ||
                        (!options_.effectCensusOutput.empty() && options_.statsOutput.empty() &&
                         options_.structureOutput.empty() && !options_.crossNodeValues);
                    if (!options_.effectCensusOutput.empty() && censusOnly) {
                        const auto capture = [&](const Cones& cones) {
                            return writeEffectCensus(options_.effectCensusOutput, graph, cones, schedule, cached != nullptr);
                        };
                        auto snapshot = schedule.cones.activityDrivenOutputs
                            ? capture(classifyConesForAnalysis(graph, options_.threads, false,
                                schedule.partitionMode == PartitionMode::EventTwoLayer))
                            : capture(schedule.cones);
                        if (cached) {
                            setSessionValue(key + "/effect-census",
                                            SessionEffectCensus{options_.effectCensusOutput, std::move(snapshot)});
                        }
                        result.artifacts.push_back(options_.effectCensusOutput.string());
                    }
                    if (!options_.eventCensusOutput.empty()) {
                        if (schedule.cones.activityDrivenOutputs) {
                            const auto cones = classifyConesForAnalysis(graph, options_.threads, false,
                                schedule.partitionMode == PartitionMode::EventTwoLayer);
                            writeEventCensus(options_.eventCensusOutput, graph, cones,
                                             options_.eventCensusCanonicalRoots);
                        } else {
                            writeEventCensus(options_.eventCensusOutput, graph, schedule.cones,
                                             options_.eventCensusCanonicalRoots);
                        }
                        result.artifacts.push_back(options_.eventCensusOutput.string());
                    }
                    if (censusOnly)
                        return result;
                    if (!options_.effectCensusOutput.empty()) {
                        const auto censusKey = key + "/effect-census";
                        const auto* census = cached && cached->verified
                            ? getSessionValue<SessionEffectCensus>(censusKey) : nullptr;
                        if (!census || census->path != options_.effectCensusOutput)
                            throw std::invalid_argument("Run the effect census after cones in this session before comparing the verified schedule");
                        const auto path = writeEffectCensusBaseline(options_.effectCensusOutput, graph, schedule,
                                                                    census->snapshot);
                        result.artifacts.push_back(path.string());
                        eraseSessionValue(censusKey);
                    }
                    const auto stats = collectStats(graph, schedule);
                    StructurePhases{graph}.recordFinal(schedule);
                    info(graph, std::string(statsVersion) + " edges=" + std::to_string(stats.edges));
                    if (!options_.statsOutput.empty()) {
                        if (!cached && schedule.partitionMode == PartitionMode::EventTwoLayer &&
                            structuralModel.sampleCount()) {
                            const auto identities = collectDetectorIdentities(graph);
                            const auto analysis = analyzeEvents(graph, schedule.cones, &identities);
                            schedule.partitionMetrics.eventGuide =
                                collectEventGuideMetrics(graph, schedule, analysis, structuralModel);
                        }
                        writeStats(options_.statsOutput, graph, schedule, stats, options_.crossNodeValues);
                        result.artifacts.push_back(options_.statsOutput.string());
                    }
                    if (!options_.structureOutput.empty()) {
                        writeStructureStats(options_.structureOutput, graph, schedule, stats,
                                            options_.structureDepth, options_.structureRetainedInstance);
                        for (const auto file : {"structure.json", "modules.tsv", "members.tsv"})
                            result.artifacts.push_back((options_.structureOutput / file).string());
                        if (crossValueStructureEnabled())
                            for (const auto file : {"cross-values.tsv", "single-reader-operations.tsv"})
                                result.artifacts.push_back((options_.structureOutput / file).string());
                    }
                    return result;
                }
                case Step::Decode:
                case Step::Cones:
                case Step::Local:
                case Step::Shape:
                case Step::VerifyPlan:
                case Step::VerifyEvents:
                case Step::Skeleton:
                    break;
            }
            if (cached) {
                cached->revision = graph.owner().revision();
                result.changed = options_.step != Step::Duplicate ||
                                 static_cast<bool>(schedule.duplicateMetrics);
            } else {
                const auto previous = graph.metadata(checkpointMetadata);
                publishSchedule(graph, schedule);
                result.changed = previous != graph.metadata(checkpointMetadata);
            }
        } catch (const std::exception& exception) {
            error(exception.what());
            result.failed = true;
        }
        return result;
    }

private:
    enum class ScheduleCheck { Legacy, Events };

    static ScheduleCheck scheduleCheck(const Schedule& schedule)
    {
        return schedule.partitionMode == PartitionMode::EventTwoLayer ? ScheduleCheck::Events : ScheduleCheck::Legacy;
    }

    void configureThreads(Schedule& schedule, PartitionMode mode) const {
        const auto groups = options_.cacheGroups.value_or(schedule.cacheGroups);
        const auto count = options_.simThreads.value_or(options_.groupCores ?
            groups * *options_.groupCores : schedule.simThreads);
        if (groups > 64 || count > 256 || count % groups || (options_.groupCores && count / groups != *options_.groupCores))
            throw std::invalid_argument("Expected cache-groups <= 64 and sim-threads = cache-groups * group-cores <= 256");
        schedule.cacheGroups = groups;
        if (count > 1 && mode != PartitionMode::EventTwoLayer)
            throw std::invalid_argument("-sim-threads > 1 requires -partition-mode=event-two-layer");
        schedule.simThreads = count;
        schedule.threadsDpi = options_.threadsDpi.value_or(schedule.threadsDpi);
    }

    static void checkEventConfiguration(PartitionMode mode, std::size_t capacity, bool eventContract,
                                        bool activityDrivenOutputs)
    {
        if (eventContract && mode != PartitionMode::EventTwoLayer)
            throw std::invalid_argument("-event-contract=1 requires -partition-mode=event-two-layer");
        if (mode != PartitionMode::EventTwoLayer)
            return;
        if (!capacity)
            throw std::invalid_argument("event-two-layer requires positive capacity");
        if (activityDrivenOutputs)
            throw std::invalid_argument("event-two-layer requires activityDrivenOutputs=0");
    }

    void reportIssues(const Graph& graph, const std::vector<std::string>& issues, PassResult& result)
    {
        for (const auto& issue : issues)
            error(graph, issue);
        result.failed |= !issues.empty();
    }

    void checkSchedule(const Graph& graph, const Schedule& schedule, ScheduleCheck check, PassResult& result)
    {
        if (check == ScheduleCheck::Events)
            runVerifyEvents(graph, schedule, result);
        else
            reportIssues(graph, verifySchedule(graph, schedule, options_.threads), result);
    }

    void verifyStageTwo(Graph& graph, const Schedule& schedule, SessionSchedule* cached,
                        ScheduleCheck check, PassResult& result)
    {
        const bool authoritative = check == scheduleCheck(schedule);
        if (cached && authoritative)
            cached->verified = false;
        checkSchedule(graph, schedule, check, result);
        if (result.failed)
            return;
        if (!options_.checkpoint.empty()) {
            if (&graph.owner() != &design()) throw std::invalid_argument("Task demand requires in-memory scheduling");
            if (!authoritative)
                throw std::invalid_argument("Stage-two checkpoint requires the verifier for its partition mode");
            if (cached)
                publishSchedule(graph, schedule);
            simplify::writeCheckpoint(design(), {graph.symbol()}, options_.checkpoint);
            result.artifacts.push_back(options_.checkpoint.string());
        }
        if (cached && authoritative) {
            cached->revision = graph.owner().revision();
            cached->verified = true;
        }
    }

    void runVerifyEvents(const Graph& graph, const Schedule& schedule, PassResult& result)
    {
        auto verification = verifyScheduleEvents(graph, schedule, options_.eventDiagnosticLimit);
        for (auto& diagnostic : verification.diagnostics)
            error(graph, std::move(diagnostic));
        for (const auto& [key, count] : verification.reasons) {
            const auto& [check, reason] = key;
            info(graph, "event verification reason: check=" + std::string(eventCheckName(check)) +
                        " reason=" + reason + " count=" + std::to_string(count));
        }
        info(graph, "event verification coverage: top_to_gate=" + std::to_string(verification.topToGate) +
                    " legacy_top_to_gate=" + std::to_string(verification.legacyTopToGate) +
                    " legacy_top_to_gate_violations=" + std::to_string(verification.legacyTopToGateViolations) +
                    " semantic=" + (verification.hasSemanticOwnership ? "checked" : "absent"));
        std::string summary = "event verification summary:";
        for (std::size_t i = 0; i < verification.counts.size(); ++i) {
            summary += " " + std::string(eventCheckName(static_cast<EventCheck>(i))) +
                       "=" + std::to_string(verification.counts[i]);
            result.failed |= verification.counts[i] != 0;
        }
        if (result.failed)
            error(graph, std::move(summary));
        else
            info(graph, std::move(summary));
    }

    void annotateDecoders(PassResult& result)
    {
        for (auto* graph : selectDecodeGraphs()) {
            if (graph->metadata(simplify::importMetadata) != AttributeValue(true))
                throw std::runtime_error("Stage-one import is required for " + graph->symbol());
            result.changed |= annotateDecodeFamilies(*graph);
            const auto count = std::get<int64_t>(graph->metadata(decodeFamilyCountMetadata).value_or(int64_t{0}));
            const auto comparisons = std::get<int64_t>(
                graph->metadata(decodeComparisonCountMetadata).value_or(int64_t{0}));
            info(*graph, "stage-one decoder families=" + std::to_string(count) +
                         " comparisons=" + std::to_string(comparisons));
        }
    }

    std::vector<Graph*> selectDecodeGraphs()
    {
        if (!options_.top.empty()) {
            if (auto* graph = design().findGraph(options_.top))
                return {graph};
            throw std::runtime_error("Unknown stage-one top " + options_.top);
        }
        if (graphKernel())
            return graphs();
        std::vector<Graph*> tops;
        for (const auto& name : design().topGraphs())
            tops.push_back(design().findGraph(name));
        if (tops.empty() && design().graphs().size() == 1)
            tops = graphs();
        if (tops.empty())
            throw std::runtime_error("Stage one requires a top graph or -top=NAME");
        return tops;
    }

    event_staged::SessionPlan* preparePlan(const Graph& graph, PassResult& result)
    {
        if (!session())
            throw std::invalid_argument("Stage three requires a pass session from local through emit");
        const auto key = event_staged::planSessionKey(graph);
        const auto scheduleKey = scheduleSessionKey(graph);
        auto* cached = getSessionValue<SessionSchedule>(scheduleKey);
        const bool hasSchedule = cached && cached->matches(graph);
        auto* plan = getSessionValue<event_staged::SessionPlan>(key);
        if (!plan || !plan->matches(graph) || hasSchedule) {
            if (hasSchedule && !cached->verified)
                throw std::invalid_argument("Verify the current stage-two schedule in this session first");
            auto schedule = hasSchedule ? std::move(cached->schedule) : readSchedule(graph);
            if (hasSchedule) eraseSessionValue(scheduleKey);
            eraseSessionValue(key);
            if (!hasSchedule) {
                checkSchedule(graph, schedule, scheduleCheck(schedule), result);
                if (result.failed)
                    return nullptr;
            }
            setSessionValue(key, event_staged::SessionPlan{&graph.owner(), graph.id(), graph.owner().revision(),
                                                          std::move(schedule)},
                            "grhsim.partition.plan");
            plan = getSessionValue<event_staged::SessionPlan>(key);
        }
        plan->shape.reset();
        plan->skeleton.reset();
        plan->verified = false;
        return plan;
    }

    void runLocal(const Graph& graph, PassResult& result)
    {
        auto* plan = preparePlan(graph, result);
        if (!plan)
            return;
        plan->local = buildLocalPlan(graph, plan->schedule, options_.local, options_.threads);
        const auto& local = *plan->local;
        const auto& stats = local.stats;
        const auto rewrites = "width=" + std::to_string(stats.maskElisions) +
            " cse=" + std::to_string(stats.cse) + " copy=" + std::to_string(stats.copy) +
            " dead=" + std::to_string(stats.dead) + " loads=" + std::to_string(stats.loadElisions) +
            " conditions=" + std::to_string(stats.conditionElisions) +
            " select_logic=" + std::to_string(stats.selectLogic) +
            " select_chains=" + std::to_string(stats.selectChains);
        if (plan->schedule.partitionMode != PartitionMode::EventTwoLayer) {
            info(graph, rewrites);
            return;
        }

        std::size_t runs = 0, groupedWrites = 0, singleWrites = 0;
        std::size_t largest = noNode;
        for (std::size_t i = 0; i < local.nodes.size(); ++i) {
            const auto& node = plan->schedule.nodes[i];
            if (largest == noNode || node.members.size() > plan->schedule.nodes[largest].members.size())
                largest = i;
            if (const auto& guards = local.nodes[i].guards) {
                runs += guards->runs.size();
                singleWrites += guards->producers.size();
                for (const auto& run : guards->runs)
                    groupedWrites += run.end - run.begin;
            }
        }
        info(graph, "event local plan: " + rewrites +
            " aggregateReads=" + std::to_string(stats.aggregateReads) +
            " aggregateWrites=" + std::to_string(stats.aggregateWrites) +
            " guard_runs=" + std::to_string(runs) + " grouped_writes=" + std::to_string(groupedWrites) +
            " single_writes_with_producers=" + std::to_string(singleWrites));
        if (largest == noNode)
            return;
        const auto& node = plan->schedule.nodes[largest];
        const auto& guards = local.nodes[largest].guards;
        const auto writes = std::ranges::count_if(node.members, [&](auto member) {
            return isWrite(graph.opKind(member));
        });
        std::size_t covered = 0, longest = 0, deferred = 0;
        if (guards) {
            deferred = guards->deferred.size();
            for (const auto& run : guards->runs) {
                covered += run.end - run.begin;
                longest = std::max(longest, run.end - run.begin);
            }
        }
        info(graph, "event local largest box: node=" + std::to_string(largest) +
            " members=" + std::to_string(node.members.size()) + " writes=" + std::to_string(writes) +
            " guard_runs=" + std::to_string(guards ? guards->runs.size() : 0) +
            " grouped_writes=" + std::to_string(covered) + " longest_run=" + std::to_string(longest) +
            " deferred_values=" + std::to_string(deferred));
    }

    void runShape(const Graph& graph, PassResult& result)
    {
        auto* plan = preparePlan(graph, result);
        if (!plan)
            return;
        const auto& options = options_.shape;
        if (plan->schedule.stateCut && !plan->schedule.stateCut->hierarchical &&
            (options.dynamicCounts || options.sampleState || !options.elidePerfCounters)) {
            // Instrumentation can be requested after merge. Rebuild the full
            // dependency DAG, including WAR, before choosing adaptive tasks.
            plan->schedule.stateCut.reset();
            partitionGraph(graph, plan->schedule, options_.threads);
            if (plan->local) plan->local = buildLocalPlan(graph, plan->schedule, options_.local, options_.threads);
        }
        const bool segmentLargeSupernodes = options.segmentLargeSupernodes.value_or(
            plan->schedule.partitionMode == PartitionMode::EventTwoLayer);
        auto* sessionModel = getSessionValue<guide::Model>(guide::modelSessionKey(graph));
        plan->shape = planShape(graph.owner(), graph, plan->schedule, options_.threads, options.maxFunctionOps,
                                options.dynamicCounts, plan->local ? &*plan->local : nullptr,
                                options.preciseRoundContinuation, options.activityWordRegisters,
                                options.elidePerfCounters, segmentLargeSupernodes, options.sampleState,
                                options.segmentMaxOps, options.dispatch == emit::ComputeDispatch::GsimByte, options.backdoor,
                                options_.top, sessionModel);
        if (plan->shape->activity.hotPlan) {
            const auto& hp = *plan->shape->activity.hotPlan;
            info(graph, "hot_plan: direct_nodes=" + std::to_string(hp.directNodes) +
                        " dead_bytes=" + std::to_string(hp.deadBytes) +
                        " guarded_groups=" + std::to_string(hp.guardedGroups) +
                        " guarded_members=" + std::to_string(hp.guardedMembers) +
                        " elided_value_cmps=" + std::to_string(hp.elidedValueComparisons) +
                        " pull_fallbacks=" + std::to_string(hp.pullFallbackRows.size()));
        }
        if (plan->shape->sparseCommit && plan->shape->sparseCommit->enabled) {
            const auto& sc = *plan->shape->sparseCommit;
            std::size_t activeOwners = 0, activeAnchors = 0, legacyCount = 0;
            for (const auto& l : sc.lanes) if (l.stateCount) ++activeOwners;
            for (const auto& a : sc.byAnchor) if (!a.empty()) ++activeAnchors;
            for (auto v : sc.isLegacyState) if (v) ++legacyCount;
            info(graph, "sparse_commit: states=" + std::to_string(sc.entries.size()) +
                        " owners=" + std::to_string(activeOwners) +
                        " anchors=" + std::to_string(activeAnchors) +
                        " legacy=" + std::to_string(legacyCount) +
                        " dyn_mask=" + std::to_string(sc.dynamicMaskEnabled ? 1 : 0));
        }
        if (plan->schedule.partitionMode == PartitionMode::EventTwoLayer) {
            const auto& shape = *plan->shape;
            std::size_t accumulatorNodes = 0;
            std::size_t valuePublicationRows = 0;
            std::size_t statePublicationRows = 0;
            std::size_t reactivateSites = 0;
            for (const auto& publications : shape.activity.nodePublications) {
                accumulatorNodes += !publications.words.empty();
                valuePublicationRows += publications.valueRows.size();
                statePublicationRows += publications.stateRows.size();
                reactivateSites += publications.reactivateSites.size();
            }
            const auto fullWords = plan->schedule.compute.size() / emit::activityWordBits;
            const std::size_t tailWords = plan->schedule.compute.size() % emit::activityWordBits != 0;
            std::vector<std::size_t> topSlots(fullWords);
            for (NodeId node = 0; node < shape.nodeGates.size(); ++node) {
                const auto word = shape.activity.slots[node] / emit::activityWordBits;
                if (word < fullWords && shape.nodeGates[node] == "true")
                    ++topSlots[word];
            }
            const auto allTopWords = std::ranges::count(topSlots, emit::activityWordBits);
            const auto allGateWords = std::ranges::count(topSlots, 0);
            const auto& continuation = shape.activity.publications;
            std::size_t valueBits = 0, readerBits = 0, writerBits = 0, leafBits = 0;
            for (std::size_t i = 0; i < shape.activity.values.size(); ++i)
                for (const auto& mask : shape.activity.valueMasks(i)) valueBits += std::popcount(mask.mask);
            for (const auto& mask : shape.activity.stateWords) {
                readerBits += std::popcount(mask.readers);
                writerBits += std::popcount(mask.writers);
            }
            for (const auto& [op, row] : shape.activity.leafReaders)
                for (const auto& mask : row) leafBits += std::popcount(mask.readers);
            const auto stickyPrivate = std::ranges::count_if(shape.activity.stickyEnable,
                [&](const auto& entry) { return shape.privateWrites.contains(entry.first); });
            info(graph, "event shape plan: members=" + std::to_string(shape.members.size()) +
                        " boundary_slots=" + std::to_string(shape.boundaryValues.size()) +
                        " output_blocks=" + std::to_string(shape.outputBlockEnds.size()) +
                        " activity_accumulator_nodes=" + std::to_string(accumulatorNodes) +
                        " shared_value_publication_rows=" + std::to_string(valuePublicationRows) +
                        " shared_state_publication_rows=" + std::to_string(statePublicationRows) +
                        " reactivate_sites=" + std::to_string(reactivateSites) +
                        " sticky_enable_nodes=" + std::to_string(shape.activity.stickyEnable.size()) +
                        " sticky_private_nodes=" + std::to_string(stickyPrivate) +
                        " activity_value_bits=" + std::to_string(valueBits) +
                        " state_reader_bits=" + std::to_string(readerBits) +
                        " state_writer_bits=" + std::to_string(writerBits) +
                        " leaf_reader_bits=" + std::to_string(leafBits) +
                        " event_detector_slots=" + std::to_string(shape.eventDetectorSlots.size()) +
                        " activity_words=" + std::to_string(fullWords + tailWords) +
                        " all_top_words=" + std::to_string(allTopWords) +
                        " all_gate_words=" + std::to_string(allGateWords) +
                        " mixed_words=" + std::to_string(fullWords - allTopWords - allGateWords) +
                        " tail_words=" + std::to_string(tailWords) +
                        " again_state_unfiltered=" + std::to_string(continuation.againStateCandidates) +
                        " again_state_sites=" + std::to_string(continuation.againStateSites) +
                        " again_boundary_unfiltered=" + std::to_string(continuation.againBoundaryCandidates) +
                        " again_boundary_sites=" + std::to_string(continuation.againBoundarySites) +
                        " need_event_inputs=" + std::to_string(shape.activity.eventInputs.size()) +
                        " need_event_states=" + std::to_string(std::ranges::count_if(shape.activity.states,
                            &emit::ActivityPlan::StateRow::eventResample)) +
                        " need_event_boundaries=" + std::to_string(std::ranges::count_if(shape.activity.values,
                            &emit::ActivityPlan::ValueRow::eventResample)) +
                        " observable_event_pulses=" + std::to_string(shape.activity.observableEventPulses));
        }
    }

    event_staged::SessionPlan& requirePlan(const Graph& graph)
    {
        const auto key = event_staged::planSessionKey(graph);
        auto* plan = getSessionValue<event_staged::SessionPlan>(key);
        if (!plan || !plan->matches(graph))
            throw std::invalid_argument("Run grhsim-partition-shape on the current checkpoint in this session first");
        return *plan;
    }

    void runVerifyPlan(Graph& graph, PassResult& result)
    {
        auto& plan = requirePlan(graph);
        const bool eventTwoLayer = plan.schedule.partitionMode == PartitionMode::EventTwoLayer;
        if (!plan.shape)
            throw std::invalid_argument("Run grhsim-partition-shape again to verify a consumed shape");
        plan.verified = false;
        plan.skeleton.reset();
        checkSchedule(graph, plan.schedule, scheduleCheck(plan.schedule), result);
        const auto* local = plan.local ? &*plan.local : nullptr;
        if (eventTwoLayer && !local)
            throw std::invalid_argument("Run grhsim-partition-local on the current checkpoint in this session first");
        if (local) {
            const auto issues = verifyLocalPlan(graph, plan.schedule, *local, options_.threads);
            if (eventTwoLayer)
                info(graph, "event local verification: violations=" + std::to_string(issues.size()));
            reportIssues(graph, issues, result);
        }
        const auto shapeIssues = verifyShape(graph, plan.schedule, *plan.shape, options_.threads, local);
        if (eventTwoLayer)
            info(graph, "event shape verification: violations=" + std::to_string(shapeIssues.size()));
        reportIssues(graph, shapeIssues, result);
        if (result.failed)
            return;
        if (!options_.checkpoint.empty()) {
            if (&graph.owner() != &design()) throw std::invalid_argument("Task demand requires in-memory scheduling");
            if (std::ranges::find(graph.metadata(), checkpointMetadata, &AttrKV::key) ==
                graph.metadata().end())
                publishSchedule(graph, plan.schedule);
            simplify::writeCheckpoint(design(), {graph.symbol()}, options_.checkpoint);
            result.artifacts.push_back(options_.checkpoint.string());
            plan.revision = graph.owner().revision();
        }
        plan.verified = true;
    }

    void runSkeleton(const Graph& graph)
    {
        auto& plan = requirePlan(graph);
        if (!plan.verified)
            throw std::invalid_argument("Run grhsim-partition-verify-plan in this session first");
        if (!plan.shape)
            throw std::invalid_argument("Run grhsim-partition-shape again to rebuild the skeleton");
        auto shape = std::move(*plan.shape);
        plan.shape.reset();
        plan.skeleton.reset();
        plan.skeleton = planSkeleton(graph, plan.schedule, std::move(shape), options_.skeleton,
                                     options_.threads);
    }

    Graph& selectGraph()
    {
        if (!options_.top.empty()) {
            if (auto* graph = design().findGraph(options_.top))
                return *graph;
            const auto prefix = options_.step == Step::VerifyPlan ? "Unknown stage-three top " : "Unknown stage-two top ";
            throw std::invalid_argument(prefix + options_.top);
        }
        if (graphKernel() && graphs().size() == 1)
            return *graphs().front();
        if (design().topGraphs().size() == 1)
            return *design().findGraph(design().topGraphs().front());
        if (graphs().size() == 1)
            return *graphs().front();
        throw std::invalid_argument(options_.step == Step::VerifyPlan
            ? "Stage three requires a single top graph or -top=NAME"
            : "Stage two requires a single top graph or -top=NAME");
    }

    Options options_;
};

bool parseNonnegative(std::string_view value, std::size_t& output, std::size_t maximum)
{
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, output);
    return parsed.ec == std::errc{} && parsed.ptr == end &&
           output <= maximum;
}

bool parsePositive(std::string_view value, std::size_t& output,
                   std::size_t maximum = static_cast<std::size_t>(INT64_MAX))
{
    return parseNonnegative(value, output, maximum) && output > 0;
}

bool applyLocalOption(LocalOptions& options, std::string_view key, std::string_view value)
{
    if (value != "0" && value != "1") return false;
    bool* setting = nullptr;
    if (key == "-widths") setting = &options.widths;
    if (key == "-cse") setting = &options.cse;
    if (key == "-dead") setting = &options.dead;
    if (key == "-selects") setting = &options.selects;
    if (key == "-loads") setting = &options.loads;
    if (key == "-known-bits") setting = &options.knownBits;
    if (key == "-wide-slices") setting = &options.wideSlices;
    if (key == "-aggregates") setting = &options.aggregates;
    if (key == "-effect-nodes") setting = &options.effectNodes;
    if (!setting) return false;
    *setting = value == "1";
    return true;
}

bool parseComputeDispatch(std::string_view value, emit::ComputeDispatch& dispatch)
{
    if (value == "switch") dispatch = emit::ComputeDispatch::Switch;
    else if (value == "straight") dispatch = emit::ComputeDispatch::Straight;
    else if (value == "gsim-byte") dispatch = emit::ComputeDispatch::GsimByte;
    else return false;
    return true;
}

bool applyShapeOption(ShapeOptions& options, std::string_view key, std::string_view value)
{
    if (key == "-dispatch") return parseComputeDispatch(value, options.dispatch);
    if (key == "-max-function-ops")
        return parsePositive(value, options.maxFunctionOps, std::numeric_limits<std::size_t>::max());
    if (key == "-segment-max-ops") {
        std::size_t parsed = 0;
        if (!parsePositive(value, parsed, std::numeric_limits<std::size_t>::max()))
            return false;
        options.segmentMaxOps = parsed;
        return true;
    }
    if (key == "-round-continuation") {
        options.preciseRoundContinuation = value == "precise";
        return value == "legacy" || value == "precise";
    }
    if (value != "0" && value != "1") return false;
    if (key == "-segment-large-supernodes") {
        options.segmentLargeSupernodes = value == "1";
        return true;
    }
    bool* setting = nullptr;
    if (key == "-dynamic-counts") setting = &options.dynamicCounts;
    if (key == "-activity-word-registers") setting = &options.activityWordRegisters;
    if (key == "-elide-perf-counters") setting = &options.elidePerfCounters;
    if (key == "-sample-state") setting = &options.sampleState;
    if (key == "-backdoor") setting = &options.backdoor;
    if (!setting) return false;
    *setting = value == "1";
    return true;
}

bool applySkeletonOption(SkeletonOptions& options, std::string_view key, std::string_view value)
{
    const auto maximum = std::numeric_limits<std::size_t>::max();
    if (key == "-max-function-ops")
        return parsePositive(value, options.maxFunctionOps, maximum);
    if (key == "-max-tu-bytes")
        return parsePositive(value, options.maxTuBytes, maximum);
    if (key == "-max-tu-functions")
        return parsePositive(value, options.maxTuFunctions, maximum);
    if (key == "-max-eval-rounds")
        return parsePositive(value, options.maxEvalRounds, maximum);
    if (key == "-max-fixed-point-rounds")
        return parsePositive(value, options.maxFixedPointRounds, maximum);
    if (key == "-gsim-byte-node-budget")
        return parsePositive(value, options.gsimByteNodeBudget, maximum);
    if (key == "-gsim-byte-batch-budget")
        return parsePositive(value, options.gsimByteBatchBudget, maximum);
    if (key == "-dispatch") return parseComputeDispatch(value, options.dispatch);
    if (key == "-activity-word-direct-dispatch") {
        if (value == "0")
            options.activityWordDispatch = emit::ActivityWordDispatch::Switch;
        else if (value == "1")
            options.activityWordDispatch = emit::ActivityWordDispatch::Direct;
        else if (value == "2")
            options.activityWordDispatch = emit::ActivityWordDispatch::SetBits;
        else
            return false;
        return true;
    }
    if (value != "0" && value != "1") return false;
    bool* setting = nullptr;
    if (key == "-dynamic-counts") setting = &options.dynamicCounts;
    if (key == "-activity-word-registers") setting = &options.activityWordRegisters;
    if (key == "-elide-perf-counters") setting = &options.elidePerfCounters;
    if (key == "-inline-limits") setting = &options.inlineLimits;
    if (!setting) return false;
    *setting = value == "1";
    return true;
}
std::unique_ptr<Pass> makePassForStep(std::string_view name, Step step,
                                      std::span<const std::string_view> arguments,
                                      std::string& error)
{
    Options options{.step = step};
    std::unordered_set<std::string_view> seen;
    for (const auto argument : arguments) {
        const auto separator = argument.find('=');
        const auto key = argument.substr(0, separator);
        if (argument == "-in-memory" && options.step != Step::Decode &&
            options.step != Step::Local && options.step != Step::Shape && options.step != Step::VerifyPlan &&
            options.step != Step::Skeleton &&
            seen.insert(key).second) {
            options.inMemory = true;
            continue;
        }
        if (argument == "-cross-node-values" && options.step == Step::Stats && seen.insert(key).second) {
            options.crossNodeValues = true;
            continue;
        }
        if (argument == "-event-census-only" && options.step == Step::Stats && seen.insert(key).second) {
            options.eventCensusOnly = true;
            continue;
        }
        if (argument == "-event-census-canonical-roots" && options.step == Step::Stats && seen.insert(key).second) {
            options.eventCensusCanonicalRoots = true;
            continue;
        }
        if (options.step == Step::Partition &&
            (argument == "-unbounded-same-source" || argument == "-unbounded-writes") &&
            seen.insert(key).second) {
            if (argument == "-unbounded-same-source") options.unboundedSameSource = true;
            else options.unboundedWrites = true;
            continue;
        }
        if (argument == "-state-cut" && options.step == Step::Partition && seen.insert(key).second) {
            options.stateCut = true;
            continue;
        }
        if (argument == "-exact-wake-sources" && options.step == Step::Partition && seen.insert(key).second) {
            options.exactWakeSources = true;
            continue;
        }
        if (argument == "-same-source-adjacent" && options.step == Step::Partition && seen.insert(key).second) {
            options.sameSourceAdjacent = true;
            continue;
        }
        if (argument == "-topo-mincut" && options.step == Step::Partition && seen.insert(key).second) {
            options.topoMinCut = true;
            continue;
        }
        if (argument == "-inline-capacity" && options.step == Step::Partition && seen.insert(key).second) {
            options.inlineCapacity = true;
            continue;
        }
        if (argument == "-same-activity" && options.step == Step::Partition && seen.insert(key).second) {
            options.sameActivity = true;
            continue;
        }
        if (argument == "-split-activity" && options.step == Step::Partition && seen.insert(key).second) {
            options.splitActivity = true;
            continue;
        }
        const auto value = separator == std::string_view::npos ? std::string_view{} : argument.substr(separator + 1);
        if (!value.empty() && seen.insert(key).second) {
            if (key == "-top") {
                options.top = value;
                continue;
            }
            const auto maxThreads = options.step == Step::Decode || options.step == Step::Local ||
                                    options.step == Step::Shape || options.step == Step::VerifyPlan ||
                                    options.step == Step::Skeleton
                ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(INT64_MAX);
            if (key == "-threads" && parsePositive(value, options.threads, maxThreads))
                continue;
            if (key == "-diagnostic-limit" && options.step == Step::VerifyEvents &&
                parseNonnegative(value, options.eventDiagnosticLimit, std::numeric_limits<std::size_t>::max()))
                continue;
            if (options.step == Step::Local && applyLocalOption(options.local, key, value))
                continue;
            if (options.step == Step::Shape && applyShapeOption(options.shape, key, value))
                continue;
            if (options.step == Step::Skeleton && applySkeletonOption(options.skeleton, key, value))
                continue;
            if (key == "-activity-driven-outputs" && options.step == Step::Cones &&
                (value == "0" || value == "1")) {
                options.activityDrivenOutputs = (value == "1");
                continue;
            }
            if (options.step == Step::Cones || options.step == Step::Partition) {
                std::size_t count = 0;
                if (key == "-cache-groups" && parsePositive(value, count, 64)) {
                    options.cacheGroups = count;
                    continue;
                }
                if (key == "-group-cores" && parsePositive(value, count, 256)) {
                    options.groupCores = count;
                    continue;
                }
                if (key == "-sim-threads" && parsePositive(value, count, 256)) {
                    options.simThreads = count;
                    continue;
                }
                if (key == "-threads-dpi" && (value == "none" || value == "all")) {
                    options.threadsDpi = value == "all" ? ThreadsDpi::All : ThreadsDpi::None;
                    continue;
                }
            }
            if (key == "-capacity" && (options.step == Step::Cones || options.step == Step::Partition)) {
                std::size_t capacity = 0;
                if (parsePositive(value, capacity)) {
                    options.capacity = capacity;
                    continue;
                }
            }
            if (key == "-split-activity-min-members" && options.step == Step::Partition &&
                parsePositive(value, options.splitActivityMinMembers))
                continue;
            if (key == "-partition-mode" && (options.step == Step::Cones || options.step == Step::Partition)) {
                constexpr std::pair<std::string_view, PartitionMode> modes[] = {
                    {"legacy", PartitionMode::Legacy}, {"equal", PartitionMode::Equal},
                    {"adjacent", PartitionMode::Adjacent}, {"graph", PartitionMode::Graph},
                    {"pack", PartitionMode::Pack}, {"semantic", PartitionMode::Semantic},
                    {"event-two-layer", PartitionMode::EventTwoLayer},
                };
                const auto mode = std::ranges::find_if(modes, [&](const auto& entry) { return entry.first == value; });
                if (mode != std::end(modes)) {
                    options.partitionMode = mode->second;
                    continue;
                }
            }
            if (key == "-partition-profile" && options.step == Step::Partition) {
                options.partitionProfile = value;
                continue;
            }
            if (key == "-event-contract" && (options.step == Step::Cones || options.step == Step::Partition) &&
                (value == "0" || value == "1")) {
                options.eventContract = value == "1";
                continue;
            }
            if (key == "-semantic-ownership-output" && options.step == Step::Partition) {
                options.semanticOwnershipOutput = value;
                continue;
            }
            if (key == "-boundary-cost" && options.step == Step::Partition) {
                std::size_t cost = 0;
                if (parsePositive(value, cost)) {
                    options.boundaryCost = cost;
                    continue;
                }
            }
            if (key == "-wake-cost" && options.step == Step::Partition && parsePositive(value, options.wakeCost))
                continue;
            if (key == "-fixed-cost" && options.step == Step::Partition) {
                std::size_t cost = 0;
                if (parseNonnegative(value, cost)) {
                    options.fixedCost = cost;
                    continue;
                }
            }
            if (key == "-cluster-copies" && options.step == Step::Partition &&
                parseNonnegative(value, options.clusterCopies, INT64_MAX))
                continue;
            if (key == "-epsilon" && (options.step == Step::Duplicate || options.step == Step::Partition)) {
                const auto end = value.data() + value.size();
                auto& epsilon = options.duplication.epsilon;
                const auto parsed = std::from_chars(value.data(), end, epsilon);
                if (parsed.ec == std::errc{} && parsed.ptr == end &&
                    std::isfinite(epsilon) && epsilon >= 0 && epsilon <= 1)
                    continue;
            }
            if (options.step == Step::Duplicate) {
                if (key == "-max-members" && parsePositive(value, options.duplication.maxMembers))
                    continue;
                if (key == "-boundary-cost" && parsePositive(value, options.duplication.boundaryCost))
                    continue;
                if (key == "-wake-cost" && parseNonnegative(value, options.duplication.wakeCost))
                    continue;
                if (key == "-fixed-cost" && parseNonnegative(value, options.duplication.fixedCost))
                    continue;
                if (key == "-decisions-output") {
                    options.decisionsOutput = value;
                    continue;
                }
            }
            if (key == "-checkpoint" && (options.step == Step::Verify || options.step == Step::VerifyEvents ||
                                        options.step == Step::VerifyPlan)) {
                options.checkpoint = value;
                continue;
            }
            if (key == "-model-output" && options.step == Step::Stats) {
                options.statsOutput = value;
                continue;
            }
            if (options.step == Step::Stats) {
                if (key == "-event-census-output" && !value.empty()) {
                    options.eventCensusOutput = value;
                    continue;
                }
                if (key == "-effect-census-output" && !value.empty()) {
                    options.effectCensusOutput = value;
                    continue;
                }
                if (key == "-structure-output") {
                    options.structureOutput = value;
                    continue;
                }
                if (key == "-structure-depth" && parsePositive(value, options.structureDepth))
                    continue;
                if (key == "-structure-retained-instance") {
                    options.structureRetainedInstance = value;
                    continue;
                }
            }
        }
        error = "Invalid " + std::string(name) + " option: " + std::string(argument);
        return nullptr;
    }
    if (options.step == Step::Shape || options.step == Step::Skeleton) {
        // The stand-alone launcher can use the same budgets as emit.mk.
        // Explicit pass arguments take precedence, including in a child make.
        const auto readBudget = [&](std::string_view key, const char* variable) {
            if (seen.contains(key)) return true;
            const auto* value = std::getenv(variable);
            if (!value || !*value) return true;
            if (options.step == Step::Shape && applyShapeOption(options.shape, key, value)) return true;
            if (options.step == Step::Skeleton && applySkeletonOption(options.skeleton, key, value)) return true;
            error = "Invalid " + std::string(variable) + ": " + value;
            return false;
        };
        if (!readBudget("-max-function-ops", "GRHSIM_EMIT_MAX_FUNCTION_OPS")) return nullptr;
        if (options.step == Step::Skeleton &&
            (!readBudget("-gsim-byte-node-budget", "GRHSIM_EMIT_GSIM_BYTE_NODE_BUDGET") ||
             !readBudget("-gsim-byte-batch-budget", "GRHSIM_EMIT_GSIM_BYTE_BATCH_BUDGET")))
            return nullptr;
    }
    if ((step == Step::Shape || step == Step::Skeleton) && !seen.contains("-elide-perf-counters")) {
        const auto* elide = std::getenv("GRHSIM_EVENT_ELIDE_PERF_COUNTERS");
        const auto* perf = std::getenv("WOLVRIX_GRHSIM_PERF");
        if (elide && *elide && std::string_view(elide) != "0" && std::string_view(elide) != "1") {
            error = "Invalid GRHSIM_EVENT_ELIDE_PERF_COUNTERS: " + std::string(elide);
            return nullptr;
        }
        const bool omit = elide && *elide ? *elide == '1' :
            emit::defaultElidePerfCounters && !(perf && std::string_view(perf) == "1");
        options.shape.elidePerfCounters = options.skeleton.elidePerfCounters = omit;
    }
    if (options.eventCensusOnly && (options.eventCensusOutput.empty() ||
                                     !options.statsOutput.empty() || !options.structureOutput.empty() ||
                                     options.crossNodeValues)) {
        error = "-event-census-only requires -event-census-output without other statistics outputs";
        return nullptr;
    }
    if (options.eventCensusCanonicalRoots && options.eventCensusOutput.empty()) {
        error = "-event-census-canonical-roots requires -event-census-output";
        return nullptr;
    }
    if (options.step == Step::Partition) {
        if (!options.semanticOwnershipOutput.empty() && options.partitionMode &&
            options.partitionMode != PartitionMode::EventTwoLayer) {
            error = "-semantic-ownership-output requires -partition-mode=event-two-layer";
            return nullptr;
        }
        const auto enabled = [](const char* name) {
            const auto* value = std::getenv(name);
            if (!value || !*value || std::string_view(value) == "0")
                return false;
            if (std::string_view(value) == "1")
                return true;
            throw std::invalid_argument(std::string("Invalid ") + name + ": " + value);
        };
        try {
            options.stateCut = options.stateCut || enabled("WOLVRIX_GRHSIM_STATE_CUT");
            options.requirePublicationSaving = enabled("GRHSIM_PARTITION_REQUIRE_PUBLICATION_SAVING");
            options.activityReservePrivate = enabled("GRHSIM_PARTITION_ACTIVITY_RESERVE_PRIVATE");
            options.expressionCapacity = enabled("GRHSIM_PARTITION_EXPRESSION_CAPACITY");
            options.splitSharedCensus = enabled("GRHSIM_PARTITION_SPLIT_SHARED_CENSUS");
            if (enabled("GRHSIM_PARTITION_SPLIT_SHARED")) {
                auto budget = defaultSplitSharedBudget;
                if (const auto* value = std::getenv("GRHSIM_PARTITION_SPLIT_SHARED_BUDGET"); value && *value) {
                    const auto end = value + std::char_traits<char>::length(value);
                    const auto parsed = std::from_chars(value, end, budget);
                    if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(budget) || budget < 0 || budget > 1)
                        throw std::invalid_argument("Invalid GRHSIM_PARTITION_SPLIT_SHARED_BUDGET: " + std::string(value));
                }
                options.splitSharedBudget = budget;
            }
        } catch (const std::invalid_argument& exception) {
            error = exception.what();
            return nullptr;
        }
        if (!options.partitionProfile.empty() && options.partitionMode &&
            options.partitionMode != PartitionMode::Adjacent && options.partitionMode != PartitionMode::Graph) {
            error = "Stage-two partition profiles require adjacent or graph mode";
            return nullptr;
        }
        if (!options.fixedCost && (!options.partitionMode || options.partitionMode == PartitionMode::Legacy)) {
            const auto* fixedCost = std::getenv("GRHSIM_PARTITION_FIXED_COST");
            if (fixedCost && *fixedCost)
                options.legacyFixedCost = fixedCost;
        }
    }
    return std::make_unique<PartitionPass>(name, std::move(options));
}

} // namespace

std::unique_ptr<core::Pass> makePartitionPass(std::string_view name,
                                              std::span<const std::string_view> arguments,
                                              std::string& error)
{
    const auto step = std::ranges::find_if(steps, [name](const auto& entry) { return entry.first == name; });
    if (step == std::end(steps)) {
        error = "Unknown stage-two pass: " + std::string(name);
        return nullptr;
    }
    return makePassForStep(name, step->second, arguments, error);
}

} // namespace wolvrix::lib::transform::partition

namespace wolvrix::lib::transform::event_staged {

std::unique_ptr<core::Pass> makePartitionStatsPass(std::span<const std::string_view> arguments,
                                                  std::string& error)
{
    return partition::makePassForStep(statsPassName, partition::Step::Stats, arguments, error);
}

} // namespace wolvrix::lib::transform::event_staged
