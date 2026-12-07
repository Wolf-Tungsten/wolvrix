#include "transform/grhsim-partition/partition.hpp"

#include "core/attributes.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;

enum class Step { Cones, Coarsen, Partition, Duplicate, Order, Verify, Model };

constexpr std::pair<std::string_view, Step> steps[] = {
    {"grhsim-partition-cones", Step::Cones}, {"grhsim-partition-coarsen", Step::Coarsen},
    {"grhsim-partition-partition", Step::Partition}, {"grhsim-partition-duplicate", Step::Duplicate},
    {"grhsim-partition-order", Step::Order}, {"grhsim-partition-verify", Step::Verify},
    {"grhsim-partition-model", Step::Model},
};

struct Options {
    Step step;
    std::size_t threads = 1;
    PartitionMode partitionMode = PartitionMode::Legacy;
    std::size_t capacity = defaultCapacity;
    bool unboundedSameSource = false;
    bool unboundedWrites = false;
    std::size_t boundaryCost = 0;
    std::size_t wakeCost = defaultWakeCost;
    std::size_t fixedCost = 0;
    DuplicateOptions duplication;
    bool inMemory = false;
    bool crossNodeValues = false;
    bool activityDrivenOutputs = false;
    std::string top;
    std::filesystem::path checkpoint;
    std::filesystem::path modelOutput;
    std::filesystem::path decisionsOutput;
    std::filesystem::path partitionProfile;
};

void writeModel(const std::filesystem::path& path, const Schedule& schedule, const Model& model,
                bool crossNodeValues)
{
    if (!path.parent_path().empty())
        std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path);
    output.imbue(std::locale::classic());
    output << std::setprecision(17)
           << "{\n  \"version\": \"" << modelVersion
           << "\",\n  \"formula\": \"edge per (value, consumer node); sum(value activity)\","
           << "\n  \"capacity\": " << schedule.capacity << ",\n  \"epsilon\": " << schedule.epsilon
           << ",\n  \"e\": " << model.edges << ",\n  \"e_w\": " << model.weightedEdges
           << ",\n  \"node_count\": " << schedule.nodes.size()
           << ",\n  \"combinational_nodes\": " << model.combinational
           << ",\n  \"write_nodes\": " << model.writes << ",\n  \"call_nodes\": " << model.calls
           << ",\n  \"nba_states\": " << model.nbaStates
           << ",\n  \"write_groups\": " << model.writeGroups
           << ",\n  \"grouped_writes\": " << model.groupedWrites
           << ",\n  \"write_group_nodes\": " << model.writeGroupNodes
           << ",\n  \"mixed_group_writes\": " << model.mixedGroupWrites
           << ",\n  \"singleton_group_writes\": " << model.singletonGroupWrites
           << ",\n  \"nba_group_writes\": " << model.nbaGroupWrites;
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
    if (crossNodeValues)
        output << ",\n  \"cross_node_values\": " << count;
    if (const auto& metrics = schedule.duplicateMetrics) {
        const auto writeCensus = [&](std::string_view name, const DuplicateCensus& census) {
            output << "\n    \"" << name << "\": {\"node_count\": " << census.nodes
                   << ", \"e\": " << census.edges << ", \"published_values\": " << census.publishedValues
                   << ", \"c_op\": " << census.cOp << '}';
        };
        const auto budget = schedule.epsilon * metrics->before.cOp;
        const auto delta = metrics->after.cOp - metrics->before.cOp;
        output << ",\n  \"duplication\": {";
        writeCensus("before", metrics->before);
        output << ',';
        writeCensus("after", metrics->after);
        output << ",\n    \"c_op_delta\": " << delta
               << ",\n    \"added_operations\": " << metrics->addedOperations
               << ",\n    \"removed_nodes\": " << metrics->removedNodes
               << ",\n    \"absorbed_consumers\": " << metrics->absorbedConsumers
               << ",\n    \"scratch_bytes\": " << metrics->scratchBytes
               << ",\n    \"budget\": " << budget
               << ",\n    \"budget_used_fraction\": " << (budget ? delta / budget : 0)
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
    writeSizes("size_distribution", model.sizes);
    writeSizes("write_size_distribution", model.writeSizes);
    output << "\n}\n";
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write stage-two model to " + path.string());
}

class StagePass final : public Pass {
public:
    StagePass(std::string_view name, Options options)
        : Pass(std::string(name), std::string(name)), options_(std::move(options))
    {
    }

    PassResult run() override
    {
        PassResult result;
        try {
            auto& graph = selectGraph();
            if (graph.metadata(simplify::importMetadata) != AttributeValue(true) ||
                graph.metadata("grhsim.model") != AttributeValue(std::string("event-staged")))
                throw std::invalid_argument("Stage two requires an imported event-staged graph " + graph.symbol());
            if (options_.inMemory && !session())
                throw std::invalid_argument("Stage two requires a session for -in-memory");
            const auto key = scheduleSessionKey(graph);
            const guide::Model emptyModel;
            const auto* sessionModel = getSessionValue<guide::Model>(guide::modelSessionKey(graph));
            const auto& guideModel = sessionModel ? *sessionModel : emptyModel;
            if (options_.step == Step::Cones) {
                Schedule schedule;
                schedule.cones = classifyCones(graph, options_.threads, options_.activityDrivenOutputs, guideModel);
                eraseSessionValue(key);
                if (options_.inMemory) {
                    graph.eraseMetadata(checkpointMetadata);
                    setSessionValue(key, SessionSchedule{design().instanceId(), graph.id(),
                                    design().revision(), std::move(schedule)}, "f54.stage2-schedule");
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
            if (cached && options_.step != Step::Model)
                cached->verified = false;
            switch (options_.step) {
                case Step::Coarsen:
                    coarsenGraph(graph, schedule, options_.threads, guideModel);
                    break;
                case Step::Partition: {
                    schedule.partitionMode = options_.partitionMode;
                    schedule.capacity = options_.capacity;
                    schedule.unboundedSameSource = options_.unboundedSameSource;
                    schedule.unboundedWrites = options_.unboundedWrites;
                    schedule.boundaryCost = options_.boundaryCost;
                    schedule.wakeCost = options_.wakeCost;
                    schedule.fixedCost = options_.fixedCost;
                    std::ifstream profile;
                    if (!options_.partitionProfile.empty()) {
                        profile.open(options_.partitionProfile);
                        if (!profile)
                            throw std::runtime_error("Cannot read stage-two partition profile " +
                                                     options_.partitionProfile.string());
                    }
                    partitionGraph(graph, schedule, options_.threads,
                                   profile.is_open() ? &profile : nullptr, guideModel);
                    const auto& metrics = schedule.partitionMetrics;
                    info(graph, "stage-two wake partition: equal=" + std::to_string(metrics.sourceMerges) +
                                " private=" + std::to_string(metrics.privateMerges) +
                                " beneficial=" + std::to_string(metrics.beneficialMerges) +
                                " units=" + std::to_string(metrics.units) +
                                " operands=" + std::to_string(metrics.dependencyOperands) +
                                " source_bytes=" + std::to_string(metrics.sourceBytes));
                    std::size_t comparisons = 0;
                    for (const auto& family : schedule.decodeFamilies)
                        comparisons += family.rows.size();
                    info(graph, "stage-two decoder families=" + std::to_string(schedule.decodeFamilies.size()) +
                                " comparisons=" + std::to_string(comparisons));
                    break;
                }
                case Step::Duplicate: {
                    std::ofstream decisions;
                    if (!options_.decisionsOutput.empty()) {
                        decisions.open(options_.decisionsOutput);
                        if (!decisions)
                            throw std::runtime_error("Cannot write stage-two decisions to " +
                                                     options_.decisionsOutput.string());
                    }
                    duplicateGraph(graph, schedule, options_.duplication, options_.threads,
                                   decisions.is_open() ? &decisions : nullptr, guideModel);
                    if (decisions.is_open()) {
                        decisions.close();
                        if (!decisions)
                            throw std::runtime_error("Cannot finish stage-two decisions");
                        result.artifacts.push_back(options_.decisionsOutput.string());
                    }
                    if (const auto& metrics = schedule.duplicateMetrics)
                        info(graph, "stage-two duplication: removed=" + std::to_string(metrics->removedNodes) +
                                    " added=" + std::to_string(metrics->addedOperations) +
                                    " scratch_bytes=" + std::to_string(metrics->scratchBytes));
                    break;
                }
                case Step::Order: {
                    const auto grouping = orderGraph(graph, schedule, options_.threads, guideModel);
                    info(graph, "stage-two write grouping: merged_nodes=" + std::to_string(grouping.mergedNodes) +
                                " capacity_splits=" + std::to_string(grouping.capacitySplits) +
                                " dependency_splits=" + std::to_string(grouping.dependencySplits) +
                                " terminal_splits=" + std::to_string(grouping.terminalSplits));
                    const auto improvement = optimizeOrderedGraph(graph, schedule, options_.threads, guideModel);
                    info(graph, "stage-two private cones: moved=" + std::to_string(improvement.privateMembers) +
                                " nodes=" + std::to_string(improvement.initialNodes) + "->" +
                                std::to_string(improvement.privateNodes) + " E=" +
                                std::to_string(improvement.initialEdges) + "->" +
                                std::to_string(improvement.privateEdges));
                    info(graph, "stage-two coalescing: writes=" + std::to_string(improvement.mergedWrites) +
                                " combinational=" + std::to_string(improvement.mergedCombinational) +
                                " crossed_combinational=" + std::to_string(improvement.crossedCombinational) +
                                " nodes=" + std::to_string(improvement.privateNodes) + "->" +
                                std::to_string(improvement.finalNodes) + " E=" +
                                std::to_string(improvement.privateEdges) + "->" +
                                std::to_string(improvement.finalEdges));
                    info(graph, "stage-two write wake order: moved_write_nodes=0 blocked_write_nodes=" +
                                std::to_string(improvement.readBeforeWriteNodes) +
                                " blocked_state_wake_edges=" +
                                std::to_string(improvement.readBeforeWriteWakeEdges));
                    break;
                }
                case Step::Verify:
                    for (const auto& issue : verifySchedule(graph, schedule, options_.threads)) {
                        error(graph, issue);
                        result.failed = true;
                    }
                    if (!result.failed && !options_.checkpoint.empty()) {
                        if (cached) publishSchedule(graph, schedule);
                        simplify::writeCheckpoint(design(), {graph.symbol()}, options_.checkpoint);
                        result.artifacts.push_back(options_.checkpoint.string());
                    }
                    if (cached && !result.failed) {
                        cached->revision = design().revision();
                        cached->verified = true;
                    }
                    return result;
                case Step::Model: {
                    const auto model = evaluateModel(graph, schedule, options_.threads);
                    info(graph, std::string(modelVersion) + " E=" + std::to_string(model.edges) +
                                " E_w=" + std::to_string(model.weightedEdges));
                    if (!options_.modelOutput.empty()) {
                        writeModel(options_.modelOutput, schedule, model, options_.crossNodeValues);
                        result.artifacts.push_back(options_.modelOutput.string());
                    }
                    return result;
                }
                case Step::Cones:
                    break;
            }
            if (cached) {
                cached->revision = design().revision();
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
    Graph& selectGraph()
    {
        if (!options_.top.empty()) {
            if (auto* graph = design().findGraph(options_.top))
                return *graph;
            throw std::invalid_argument("Unknown stage-two top " + options_.top);
        }
        if (graphKernel() && graphs().size() == 1)
            return *graphs().front();
        if (design().topGraphs().size() == 1)
            return *design().findGraph(design().topGraphs().front());
        if (graphs().size() == 1)
            return *graphs().front();
        throw std::invalid_argument("Stage two requires a single top graph or -top=NAME");
    }

    Options options_;
};

bool parseNonnegative(std::string_view value, std::size_t& output)
{
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, output);
    return parsed.ec == std::errc{} && parsed.ptr == end &&
           output <= static_cast<std::size_t>(INT64_MAX);
}

bool parsePositive(std::string_view value, std::size_t& output)
{
    return parseNonnegative(value, output) && output > 0;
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
    Options options{.step = step->second};
    std::unordered_set<std::string_view> seen;
    for (const auto argument : arguments) {
        const auto separator = argument.find('=');
        const auto key = argument.substr(0, separator);
        if (argument == "-in-memory" && seen.insert(key).second) {
            options.inMemory = true;
            continue;
        }
        if (argument == "-cross-node-values" && options.step == Step::Model && seen.insert(key).second) {
            options.crossNodeValues = true;
            continue;
        }
        if (options.step == Step::Partition &&
            (argument == "-unbounded-same-source" || argument == "-unbounded-writes") &&
            seen.insert(key).second) {
            if (argument == "-unbounded-same-source") options.unboundedSameSource = true;
            else options.unboundedWrites = true;
            continue;
        }
        const auto value = separator == std::string_view::npos ? std::string_view{} : argument.substr(separator + 1);
        if (!value.empty() && seen.insert(key).second) {
            if (key == "-top") {
                options.top = value;
                continue;
            }
            if (key == "-threads" && parsePositive(value, options.threads))
                continue;
            if (key == "-activity-driven-outputs" && options.step == Step::Cones &&
                (value == "0" || value == "1")) {
                options.activityDrivenOutputs = (value == "1");
                continue;
            }
            if (key == "-capacity" && options.step == Step::Partition && parsePositive(value, options.capacity))
                continue;
            if (key == "-partition-mode" && options.step == Step::Partition) {
                constexpr std::pair<std::string_view, PartitionMode> modes[] = {
                    {"legacy", PartitionMode::Legacy}, {"equal", PartitionMode::Equal},
                    {"adjacent", PartitionMode::Adjacent}, {"graph", PartitionMode::Graph},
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
            if (key == "-boundary-cost" && options.step == Step::Partition && parsePositive(value, options.boundaryCost))
                continue;
            if (key == "-wake-cost" && options.step == Step::Partition && parsePositive(value, options.wakeCost))
                continue;
            if (key == "-fixed-cost" && options.step == Step::Partition && parseNonnegative(value, options.fixedCost))
                continue;
            if (options.step == Step::Duplicate) {
                if (key == "-epsilon") {
                    const auto end = value.data() + value.size();
                    auto& epsilon = options.duplication.epsilon;
                    const auto parsed = std::from_chars(value.data(), end, epsilon);
                    if (parsed.ec == std::errc{} && parsed.ptr == end &&
                        std::isfinite(epsilon) && epsilon >= 0 && epsilon <= 1)
                        continue;
                }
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
            if (key == "-checkpoint" && options.step == Step::Verify) {
                options.checkpoint = value;
                continue;
            }
            if (key == "-model-output" && options.step == Step::Model) {
                options.modelOutput = value;
                continue;
            }
        }
        error = "Invalid " + std::string(name) + " option: " + std::string(argument);
        return nullptr;
    }
    if (options.step == Step::Partition) {
        const bool legacy = options.partitionMode == PartitionMode::Legacy;
        if (!options.partitionProfile.empty() &&
            options.partitionMode != PartitionMode::Adjacent && options.partitionMode != PartitionMode::Graph) {
            error = "Stage-two partition profiles require adjacent or graph mode";
            return nullptr;
        }
        if (!seen.contains("-boundary-cost"))
            options.boundaryCost = legacy ? defaultBoundaryCost : costPartitionBoundaryCost;
        if (!seen.contains("-fixed-cost"))
            options.fixedCost = legacy ? defaultFixedCost : costPartitionFixedCost;
    }
    return std::make_unique<StagePass>(name, std::move(options));
}

} // namespace wolvrix::lib::transform::partition
