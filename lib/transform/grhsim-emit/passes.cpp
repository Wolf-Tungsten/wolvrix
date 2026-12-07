#include "transform/grhsim-emit/emit.hpp"

#include "core/attributes.hpp"
#include "emit/grhsim-emit/writer.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <charconv>
#include <fstream>
#include <iomanip>
#include <map>
#include <numeric>
#include <stdexcept>

namespace wolvrix::lib::transform::emit {
namespace {

using namespace core;

enum class Step { Local, Shape, Verify, Model, Skeleton, Emit };
constexpr std::pair<std::string_view, Step> steps[] = {
    {"grhsim-emit-local", Step::Local},
    {"grhsim-emit-shape", Step::Shape},
    {"grhsim-emit-verify", Step::Verify},
    {"grhsim-emit-model", Step::Model},
    {"grhsim-emit-skeleton", Step::Skeleton},
    {"grhsim-emit-emit", Step::Emit},
};

struct Options {
    Step step;
    std::size_t threads = 1;
    std::string top;
    std::filesystem::path checkpoint;
    std::filesystem::path modelOutput;
    std::filesystem::path output;
    SkeletonOptions skeleton;
    LocalOptions local;
    bool preciseRoundContinuation = false;
    bool segmentLargeSupernodes = false;
};

struct Plan {
    const Design* owner;
    GraphId graph;
    uint64_t revision;
    partition::Schedule schedule;
    std::optional<LocalPlan> local;
    std::optional<Shape> shape;
    bool verified = false;
    std::optional<Skeleton> skeleton;
};

void makeParentDirectory(const std::filesystem::path& path)
{
    if (!path.parent_path().empty())
        std::filesystem::create_directories(path.parent_path());
}

struct Model {
    std::vector<std::size_t> nodeOperations;
    std::size_t before = 0;
    std::size_t after = 0;
    std::size_t operations = 0;
    double perOperation(std::size_t estimate) const {
        return operations ? static_cast<double>(estimate) / static_cast<double>(operations) : 0.0;
    }
};

Model evaluateModel(const partition::Schedule& schedule, const LocalPlan& local)
{
    Model model;
    model.nodeOperations.reserve(schedule.nodes.size());
    for (const auto& node : schedule.nodes) model.nodeOperations.push_back(node.members.size());
    model.operations = std::accumulate(model.nodeOperations.begin(), model.nodeOperations.end(), std::size_t{});
    model.before = local.stats.estimatedBefore;
    model.after = local.stats.estimatedAfter;
    return model;
}

void writeLocalStats(std::ostream& output, const LocalStats& stats)
{
    output << "{"
           << "\n    \"width_elisions\": " << stats.maskElisions
           << ",\n    \"cse\": " << stats.cse
           << ",\n    \"copies\": " << stats.copy
           << ",\n    \"dead\": " << stats.dead
           << ",\n    \"load_elisions\": " << stats.loadElisions
           << ",\n    \"condition_elisions\": " << stats.conditionElisions
           << ",\n    \"select_logic\": " << stats.selectLogic
           << ",\n    \"select_chains\": " << stats.selectChains
           << ",\n    \"known_masks\": " << stats.knownMasks
           << ",\n    \"known_constants\": " << stats.knownConstants
           << ",\n    \"known_identities\": " << stats.knownIdentities
           << ",\n    \"known_selects\": " << stats.knownSelects
           << ",\n    \"wide_slices\": " << stats.wideSlices
           << ",\n    \"aggregate_reads\": " << stats.aggregateReads
           << ",\n    \"row_reads_elided\": " << stats.rowReadsElided
           << ",\n    \"projected_reads\": " << stats.projectedReads
           << ",\n    \"aggregate_writes\": " << stats.aggregateWrites
           << "\n  }";
}

void writeModelRecord(const std::filesystem::path& path, const Model& model,
                      const Shape::Rewrites& rewrites, const LocalPlan& local)
{
    makeParentDirectory(path);
    std::ofstream output(path);
    output.imbue(std::locale::classic());
    output << std::setprecision(17)
           << "{\n  \"version\": \"" << modelVersion
           << "\",\n  \"formula\": \"static costs of Compute member statement forms divided by original scheduled members\","
           << "\n  \"calibration\": \"none\","
           << "\n  \"excluded\": \"dispatch, Event, Output, NBA and fixed-point iterations\","
           << "\n  \"i_op\": " << model.perOperation(model.after)
           << ",\n  \"i_op_before\": " << model.perOperation(model.before)
           << ",\n  \"i_op_after\": " << model.perOperation(model.after)
           << ",\n  \"operations\": " << model.operations
           << ",\n  \"estimated_instructions\": " << model.after
           << ",\n  \"estimated_instructions_before\": " << model.before
           << ",\n  \"estimated_instructions_after\": " << model.after
           << ",\n  \"local_rewrites\": ";
    writeLocalStats(output, local.stats);
    output << ",\n  \"local_rewrites_by_kind\": {";
    constexpr std::array kinds{"combinational", "write", "call"};
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        output << (i ? ",\n    \"" : "\n    \"") << kinds[i] << "\": ";
        writeLocalStats(output, local.byKind[i]);
    }
    output << "\n  },\n  \"rewrites\": {"
           << "\n    \"element_concats\": " << rewrites.elementConcats
           << ",\n    \"element_conversions\": " << rewrites.elementConversions
           << ",\n    \"guarded_values\": " << rewrites.guardedValues
           << ",\n    \"write_groups\": " << rewrites.writeGroups
           << ",\n    \"write_group_runs\": " << rewrites.writeGroupRuns
           << ",\n    \"grouped_writes\": " << rewrites.groupedWrites
           << ",\n    \"scalar_change_checked_writes\": " << rewrites.scalarChangeCheckedWrites
           << ",\n    \"array_change_checked_writes\": " << rewrites.arrayChangeCheckedWrites
           << ",\n    \"decode_families\": " << rewrites.decodeFamilies
           << ",\n    \"decode_comparisons\": " << rewrites.decodeComparisons
           << ",\n    \"direct_element_reads\": " << rewrites.reads.directElementReads
           << ",\n    \"inline_row_reads\": " << rewrites.reads.inlineRowReads
           << ",\n    \"borrowed_row_reads\": " << rewrites.reads.borrowedRowReads
           << ",\n    \"native_pack\": " << rewrites.reads.nativePack
           << ",\n    \"native_unpack\": " << rewrites.reads.nativeUnpack
           << ",\n    \"native_array_slices\": " << rewrites.reads.nativeArraySlices
           << "\n  }"
           << ",\n  \"node_operations\": [";
    for (std::size_t i = 0; i < model.nodeOperations.size(); ++i)
        output << (i ? ", " : "") << model.nodeOperations[i];
    output << "],\n  \"node_estimated_instructions_before\": [";
    for (std::size_t i = 0; i < local.nodes.size(); ++i)
        output << (i ? ", " : "") << local.nodes[i].estimatedBefore;
    output << "],\n  \"node_estimated_instructions_after\": [";
    for (std::size_t i = 0; i < local.nodes.size(); ++i)
        output << (i ? ", " : "") << local.nodes[i].estimatedAfter;
    output << "]\n}\n";
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write stage-three model " + path.string());
}

void writeDynamicCountMetadata(const std::filesystem::path& path, const Graph& graph,
                               const partition::Schedule& schedule)
{
    makeParentDirectory(path);
    std::ofstream output(path);
    const auto operations = graph.operations();
    const auto maxOperation = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<std::size_t> ordinals(static_cast<std::size_t>(maxOperation) + 1);
    for (std::size_t index = 0; index < operations.size(); ++index)
        ordinals[operations[index].index] = index + 1;
    output << "node\tkind\toperations\top_kinds\texamples\toperation_ordinals\n";
    for (std::size_t id = 0; id < schedule.nodes.size(); ++id) {
        const auto& node = schedule.nodes[id];
        const auto kind = node.kind == partition::NodeKind::Combinational ? "combinational" :
            node.kind == partition::NodeKind::Write ? "write" : "call";
        output << id << '\t' << kind << '\t' << node.members.size() << '\t';
        std::map<std::string_view, std::size_t> counts;
        std::vector<std::string> examples;
        const auto addExample = [&](std::string description) {
            if (examples.size() == 3)
                return;
            for (auto& c : description)
                if (c == '\t' || c == '\n' || c == '\r') c = ' ';
            if (std::ranges::find(examples, description) == examples.end())
                examples.push_back(std::move(description));
        };
        for (const auto member : node.members) {
            const auto opKind = graph.opKind(member);
            ++counts[toString(opKind)];
            if (partition::isWrite(opKind) || partition::isRead(opKind)) {
                const auto state = partition::stateDeclaration(graph, member);
                if (state.valid())
                    addExample(std::string(toString(opKind)) + " " + graph.operationDisplayName(state));
            } else if (partition::isCall(opKind)) {
                auto name = readAttribute<std::string>(graph, member, "name");
                addExample(std::string(toString(opKind)) + " " +
                    (name ? *name : graph.operationDisplayName(member)));
            }
        }
        for (const auto member : node.members) {
            if (examples.size() == 3)
                break;
            const auto description = std::string(toString(graph.opKind(member))) + " ";
            for (const auto result : graph.opResults(member))
                if (graph.valueSymbol(result).valid())
                    addExample(description + graph.valueDisplayName(result));
            if (graph.operationSymbol(member).valid())
                addExample(description + graph.operationDisplayName(member));
        }
        for (const auto member : node.members) {
            if (examples.size() == 3)
                break;
            addExample(std::string(toString(graph.opKind(member))) + " " + graph.operationDisplayName(member));
        }
        bool first = true;
        for (const auto& [opKind, count] : counts) {
            if (!first) output << ',';
            output << opKind << '=' << count;
            first = false;
        }
        output << '\t';
        first = true;
        for (const auto& example : examples) {
            if (!first) output << " | ";
            output << example;
            first = false;
        }
        output << '\t';
        for (std::size_t index = 0; index < node.members.size(); ++index) {
            if (index != 0) output << ',';
            output << ordinals[node.members[index].index];
        }
        output << '\n';
    }
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write stage-three dynamic count metadata " + path.string());
}

class StagePass final : public Pass {
public:
    StagePass(std::string_view name, Options options)
        : Pass(std::string(name), std::string(name)), options_(std::move(options)) {}

    PassResult run() override
    {
        PassResult result;
        try {
            auto& graph = selectGraph();
            if (graph.metadata(simplify::importMetadata) != AttributeValue(true) ||
                graph.metadata("grhsim.model") != AttributeValue(std::string("event-staged")))
                throw std::invalid_argument("Stage three requires an imported event-staged graph");
            const auto key = "f54.stage3.plan/" + graph.symbol();
            const auto scheduleKey = partition::scheduleSessionKey(graph);
            auto* cached = getSessionValue<partition::SessionSchedule>(scheduleKey);
            const bool hasSchedule = cached && cached->matches(graph) && cached->verified;
            auto* plan = getSessionValue<Plan>(key);
            const bool hasPlan = plan && plan->owner == &design() && plan->graph == graph.id() &&
                                 plan->revision == design().revision();
            if (options_.step == Step::Local || options_.step == Step::Shape) {
                if (!session())
                    throw std::invalid_argument("Stage three requires a pass session from local through emit");
                if (!hasPlan || hasSchedule) {
                    auto schedule = hasSchedule ? std::move(cached->schedule) : partition::readSchedule(graph);
                    if (hasSchedule) eraseSessionValue(scheduleKey);
                    eraseSessionValue(key);
                    setSessionValue(key, Plan{&design(), graph.id(), design().revision(), std::move(schedule)},
                                    "f54.stage3-plan");
                    plan = getSessionValue<Plan>(key);
                }
                plan->shape.reset();
                plan->skeleton.reset();
                plan->verified = false;
                if (options_.step == Step::Local) {
                    plan->local = buildLocalPlan(graph, plan->schedule, options_.local, options_.threads);
                    const auto& stats = plan->local->stats;
                    info(graph, "width=" + std::to_string(stats.maskElisions) +
                        " cse=" + std::to_string(stats.cse) + " copy=" + std::to_string(stats.copy) +
                        " dead=" + std::to_string(stats.dead) + " loads=" + std::to_string(stats.loadElisions) +
                        " conditions=" + std::to_string(stats.conditionElisions) +
                        " select_logic=" + std::to_string(stats.selectLogic) +
                        " select_chains=" + std::to_string(stats.selectChains));
                } else {
                    plan->shape = buildShape(design(), graph, plan->schedule, options_.threads,
                                             options_.skeleton.maxFunctionOps, options_.skeleton.dynamicCounts,
                                             plan->local ? &*plan->local : nullptr,
                                             options_.preciseRoundContinuation,
                                             options_.skeleton.activityWordRegisters,
                                             options_.skeleton.elidePerfCounters,
                                             options_.segmentLargeSupernodes);
                }
                return result;
            }
            if (!hasPlan)
                throw std::invalid_argument("Run grhsim-emit-shape on the current checkpoint in this session first");
            if (options_.step == Step::Verify) {
                if (!plan->shape)
                    throw std::invalid_argument("Run grhsim-emit-shape again to verify a consumed shape");
                plan->verified = false;
                plan->skeleton.reset();
                const auto scheduleIssues = partition::verifySchedule(graph, plan->schedule, options_.threads);
                const auto* local = plan->local ? &*plan->local : nullptr;
                const auto localIssues = local ? verifyLocalPlan(graph, plan->schedule, *local, options_.threads)
                                               : std::vector<std::string>{};
                const auto shapeIssues = verifyShape(graph, plan->schedule, *plan->shape, options_.threads, local);
                for (const auto* issues : {&scheduleIssues, &localIssues, &shapeIssues}) {
                    for (const auto& issue : *issues)
                        error(graph, issue);
                    result.failed |= !issues->empty();
                }
                if (result.failed)
                    return result;
                if (!options_.checkpoint.empty()) {
                    if (std::ranges::find(graph.metadata(), partition::checkpointMetadata, &AttrKV::key) ==
                        graph.metadata().end())
                        partition::publishSchedule(graph, plan->schedule);
                    simplify::writeCheckpoint(design(), {graph.symbol()}, options_.checkpoint);
                    result.artifacts.push_back(options_.checkpoint.string());
                    plan->revision = design().revision();
                }
                plan->verified = true;
                return result;
            }
            if (!plan->verified)
                throw std::invalid_argument("Run grhsim-emit-verify in this session first");
            if (options_.step == Step::Model) {
                const auto withoutLocal = plan->local ? LocalPlan{} : buildLocalPlan(
                    graph, plan->schedule, LocalOptions{false, false, false, false, false,
                                                       false, false, false, false}, options_.threads);
                const auto& local = plan->local ? *plan->local : withoutLocal;
                const auto model = evaluateModel(plan->schedule, local);
                info(graph, std::string(modelVersion) + " I_op=" + std::to_string(model.perOperation(model.before)) +
                    " -> " + std::to_string(model.perOperation(model.after)));
                if (!options_.modelOutput.empty()) {
                    writeModelRecord(options_.modelOutput, model,
                                     plan->shape ? plan->shape->rewrites : Shape::Rewrites{}, local);
                    result.artifacts.push_back(options_.modelOutput.string());
                }
            } else if (options_.step == Step::Skeleton) {
                if (!plan->shape)
                    throw std::invalid_argument("Run grhsim-emit-shape again to rebuild the skeleton");
                auto shape = std::move(*plan->shape);
                plan->shape.reset();
                plan->skeleton.reset();
                plan->skeleton = buildSkeleton(graph, plan->schedule, std::move(shape), options_.skeleton,
                                               options_.threads);
            } else {
                if (!plan->skeleton)
                    throw std::invalid_argument("Run grhsim-emit-skeleton in this session first");
                if (plan->skeleton->dynamicCounts != options_.skeleton.dynamicCounts)
                    throw std::invalid_argument("F54 skeleton and emit dynamic counting options must agree");
                if (options_.skeleton.dynamicCounts) {
                    const auto path = options_.output / "dynamic-count-nodes.tsv";
                    writeDynamicCountMetadata(path, graph, plan->schedule);
                    result.artifacts.push_back(path.string());
                }
                writeModel(*plan->skeleton, options_.output, options_.threads);
                result.artifacts.push_back(options_.output.string());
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
            throw std::invalid_argument("Unknown stage-three top " + options_.top);
        }
        if (graphKernel() && graphs().size() == 1)
            return *graphs().front();
        if (design().topGraphs().size() == 1)
            return *design().findGraph(design().topGraphs().front());
        if (graphs().size() == 1)
            return *graphs().front();
        throw std::invalid_argument("Stage three requires a single top graph or -top=NAME");
    }

    Options options_;
};

bool positive(std::string_view value, std::size_t& output)
{
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, output);
    return parsed.ec == std::errc{} && parsed.ptr == end && output > 0;
}

bool applyOption(Options& options, std::string_view key, std::string_view value)
{
    if (key == "-top") {
        options.top = value;
        return true;
    }
    if (key == "-threads")
        return positive(value, options.threads);
    if (options.step == Step::Local) {
        if (value != "0" && value != "1") return false;
        bool* setting = nullptr;
        if (key == "-widths") setting = &options.local.widths;
        if (key == "-cse") setting = &options.local.cse;
        if (key == "-dead") setting = &options.local.dead;
        if (key == "-selects") setting = &options.local.selects;
        if (key == "-loads") setting = &options.local.loads;
        if (key == "-known-bits") setting = &options.local.knownBits;
        if (key == "-wide-slices") setting = &options.local.wideSlices;
        if (key == "-aggregates") setting = &options.local.aggregates;
        if (key == "-effect-nodes") setting = &options.local.effectNodes;
        if (!setting) return false;
        *setting = value == "1";
        return true;
    }
    if (key == "-checkpoint" && options.step == Step::Verify) {
        options.checkpoint = value;
        return true;
    }
    if (key == "-model-output" && options.step == Step::Model) {
        options.modelOutput = value;
        return true;
    }
    if (key == "-output" && options.step == Step::Emit) {
        options.output = value;
        return true;
    }
    if (key == "-max-function-ops" && (options.step == Step::Shape || options.step == Step::Skeleton))
        return positive(value, options.skeleton.maxFunctionOps);
    if (key == "-round-continuation" && options.step == Step::Shape) {
        options.preciseRoundContinuation = value == "precise";
        return value == "legacy" || value == "precise";
    }
    if (key == "-dynamic-counts" &&
        (options.step == Step::Shape || options.step == Step::Skeleton || options.step == Step::Emit)) {
        options.skeleton.dynamicCounts = value == "1";
        return value == "0" || value == "1";
    }
    if (options.step == Step::Shape || options.step == Step::Skeleton) {
        bool* setting = nullptr;
        if (key == "-activity-word-registers") setting = &options.skeleton.activityWordRegisters;
        if (key == "-elide-perf-counters") setting = &options.skeleton.elidePerfCounters;
        if (key == "-segment-large-supernodes" && options.step == Step::Shape)
            setting = &options.segmentLargeSupernodes;
        if (key == "-inline-limits" && options.step == Step::Skeleton) setting = &options.skeleton.inlineLimits;
        if (setting) {
            *setting = value == "1";
            return value == "0" || value == "1";
        }
    }
    if (options.step != Step::Skeleton)
        return false;
    if (key == "-dispatch") {
        if (value == "switch") {
            options.skeleton.dispatch = ComputeDispatch::Switch;
            return true;
        }
        if (value == "straight") {
            options.skeleton.dispatch = ComputeDispatch::Straight;
            return true;
        }
        return false;
    }
    if (key == "-max-tu-functions")
        return positive(value, options.skeleton.maxTuFunctions);
    if (key == "-max-eval-rounds")
        return positive(value, options.skeleton.maxEvalRounds);
    if (key == "-max-fixed-point-rounds")
        return positive(value, options.skeleton.maxFixedPointRounds);
    return false;
}

} // namespace

std::unique_ptr<core::Pass> makeEmitPass(std::string_view name,
                                         std::span<const std::string_view> arguments,
                                         std::string& error)
{
    const auto step = std::ranges::find_if(steps, [name](const auto& entry) { return entry.first == name; });
    if (step == std::end(steps)) {
        error = "Unknown stage-three pass: " + std::string(name);
        return nullptr;
    }
    Options options{.step = step->second};
    std::unordered_set<std::string_view> seen;
    for (const auto argument : arguments) {
        const auto separator = argument.find('=');
        const auto key = argument.substr(0, separator);
        if (separator != std::string_view::npos && separator + 1 < argument.size() &&
            seen.insert(key).second && applyOption(options, key, argument.substr(separator + 1)))
            continue;
        error = "Invalid " + std::string(name) + " option: " + std::string(argument);
        return nullptr;
    }
    if (options.step == Step::Emit && options.output.empty()) {
        error = "grhsim-emit-emit requires -output=DIR";
        return nullptr;
    }
    return std::make_unique<StagePass>(name, std::move(options));
}

} // namespace wolvrix::lib::transform::emit
