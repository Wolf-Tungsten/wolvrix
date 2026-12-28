#include "transform/grhsim-emit/emit.hpp"

#include "../grhsim-event-session.hpp"
#include "reconstruct.hpp"
#include "../grhsim-stats.hpp"
#include "core/attributes.hpp"
#include "emit/grhsim-emit/writer.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <locale>
#include <map>
#include <numeric>
#include <stdexcept>

namespace wolvrix::lib::transform::emit {
namespace {

using namespace core;

enum class Step { Stats, Emit };
constexpr std::pair<std::string_view, Step> steps[] = {
    {"grhsim-emit", Step::Emit},
};
constexpr std::string_view legacyStatsVersion = "grhsim-emit-stats-v1";
constexpr std::string_view eventStatsVersion = "grhsim-emit-stats-v2";

struct Options {
    Step step;
    std::size_t threads = 1;
    std::size_t cacheGroups = 0, groupCores = 0;
    std::string top;
    std::filesystem::path statsOutput;
    std::filesystem::path output;
    bool dynamicCounts = false;
    bool sampleState = false;
    bool backdoor = false;
    std::filesystem::path reconstruct;
};

void makeParentDirectory(const std::filesystem::path& path)
{
    if (!path.parent_path().empty())
        std::filesystem::create_directories(path.parent_path());
}

void writeLocalStats(std::ostream& output, const partition::LocalStats& stats)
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

void writeStatsRecord(const std::filesystem::path& path, const partition::Schedule& schedule,
                      std::size_t operations, const Shape::Rewrites& rewrites,
                      const partition::LocalPlan* local, const Shape* shape)
{
    makeParentDirectory(path);
    std::ofstream output(path);
    output.imbue(std::locale::classic());
    const bool eventTwoLayer = schedule.partitionMode == partition::PartitionMode::EventTwoLayer;
    output << "{\n  \"version\": \""
           << (eventTwoLayer ? eventStatsVersion : legacyStatsVersion) << "\""
           << ",\n  \"operations\": " << operations
           << ",\n  \"local_rewrites\": ";
    const partition::LocalStats noRewrites;
    writeLocalStats(output, local ? local->stats : noRewrites);
    if (eventTwoLayer) {
        if (!shape)
            throw std::invalid_argument("Event-two-layer statistics require a verified shape plan");
        output << ",\n  \"local_rewrites_by_event\": {\n    \"top\": ";
        writeLocalStats(output, local ? local->byEvent[0] : noRewrites);
        output << ",\n    \"gate\": ";
        writeLocalStats(output, local ? local->byEvent[1] : noRewrites);
        output << "\n  }";
    } else {
        output << ",\n  \"local_rewrites_by_kind\": {";
        constexpr std::array kinds{"combinational", "write", "call"};
        for (std::size_t i = 0; i < kinds.size(); ++i) {
            output << (i ? ",\n    \"" : "\n    \"") << kinds[i] << "\": ";
            writeLocalStats(output, local ? local->byKind[i] : noRewrites);
        }
        output << "\n  }";
    }
    output << ",\n  \"rewrites\": {"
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
    for (std::size_t i = 0; i < schedule.nodes.size(); ++i)
        output << (i ? ", " : "") << schedule.nodes[i].members.size();
    output << "]";
    if (eventTwoLayer) {
        const auto& activity = shape->activity;
        const auto& continuation = activity.publications;
        std::size_t topNodes = 0;
        std::size_t gateNodes = 0;
        for (const auto& node : schedule.nodes) {
            topNodes += node.snEvent->kind == partition::EventKind::Top;
            gateNodes += node.snEvent->kind == partition::EventKind::Gate;
        }
        std::size_t allTopWords = 0;
        std::size_t allGateWords = 0;
        std::size_t mixedWords = 0;
        std::size_t topSlots = 0;
        std::size_t gateSlots = 0;
        const auto fullWords = schedule.compute.size() / activityWordBits;
        const auto tailSlots = schedule.compute.size() % activityWordBits;
        std::vector<std::size_t> topPerWord(fullWords);
        std::size_t tailTopSlots = 0;
        for (std::size_t node = 0; node < schedule.nodes.size(); ++node) {
            const auto word = activity.slots[node] / activityWordBits;
            if (word < fullWords && schedule.nodes[node].snEvent->kind == partition::EventKind::Top)
                ++topPerWord[word];
            else if (tailSlots != 0 && word == fullWords &&
                     schedule.nodes[node].snEvent->kind == partition::EventKind::Top)
                ++tailTopSlots;
        }
        for (const auto top : topPerWord) {
            allTopWords += top == activityWordBits;
            allGateWords += top == 0;
            mixedWords += top != 0 && top != activityWordBits;
        }
        const auto fullGateWords = allGateWords;
        const auto fullTopWords = allTopWords;
        for (const auto& node : schedule.nodes) {
            topSlots += node.snEvent->kind == partition::EventKind::Top;
            gateSlots += node.snEvent->kind == partition::EventKind::Gate;
        }
        std::size_t accumulatorNodes = 0;
        std::size_t valuePublicationRows = 0;
        std::size_t statePublicationRows = 0;
        std::size_t reactivateSites = 0;
        for (const auto& publications : activity.nodePublications) {
            accumulatorNodes += !publications.words.empty();
            valuePublicationRows += publications.valueRows.size();
            statePublicationRows += publications.stateRows.size();
            reactivateSites += publications.reactivateSites.size();
        }
        const auto frameFields = std::accumulate(shape->nodeSegments.begin(), shape->nodeSegments.end(),
            std::size_t{}, [](std::size_t total, const Shape::NodeSegments& segment) {
                return total + segment.fields.size();
            });
        const auto frameSlots = std::accumulate(shape->nodeSegments.begin(), shape->nodeSegments.end(),
            std::size_t{}, [](std::size_t total, const Shape::NodeSegments& segment) {
                for (const auto& field : segment.fields) {
                    const auto left = field.find('[');
                    const auto right = field.find(']', left);
                    if (left == std::string::npos || right == std::string::npos) {
                        ++total;
                    } else {
                        std::size_t count = 0;
                        const auto parsed = std::from_chars(field.data() + left + 1, field.data() + right, count);
                        total += parsed.ec == std::errc{} && parsed.ptr == field.data() + right ? count : 1;
                    }
                }
                return total;
            });
        std::size_t largestFunctionBytes = 0;
        for (std::size_t node = 0; node < shape->nodes.size(); ++node) {
            const auto& statements = shape->nodes[node];
            const auto& ends = shape->nodeSegments[node].ends;
            std::size_t begin = 0;
            const auto countBody = [&](std::size_t end) {
                std::size_t bytes = 0;
                for (std::size_t statement = begin; statement < end; ++statement)
                    bytes += statements[statement].code.size();
                largestFunctionBytes = std::max(largestFunctionBytes, bytes);
                begin = end;
            };
            if (ends.empty())
                countBody(statements.size());
            else
                for (const auto end : ends)
                    countBody(end);
        }
        output << ",\n  \"event_two_layer\": {"
               << "\n    \"supernodes\": " << schedule.nodes.size()
               << ",\n    \"supernodes_by_event\": {\"top\": " << topNodes << ", \"gate\": " << gateNodes << "}"
               << ",\n    \"activity_words\": {\"total\": " << (schedule.compute.size() / activityWordBits +
                    (schedule.compute.size() % activityWordBits != 0)) << ", \"all_top\": " << fullTopWords
               << ", \"all_gate\": " << fullGateWords << ", \"mixed\": " << mixedWords
               << ", \"tail\": " << (schedule.compute.size() % activityWordBits != 0)
               << ", \"all_top_slots\": " << std::ranges::count(topPerWord, activityWordBits)
               << ", \"all_gate_slots\": " << std::ranges::count(topPerWord, std::size_t{0})
               << ", \"mixed_words\": " << std::ranges::count_if(topPerWord, [](std::size_t top) {
                    return top != 0 && top != activityWordBits;
               }) << ", \"top_slots_in_full_words\": " << std::accumulate(topPerWord.begin(), topPerWord.end(),
                    std::size_t{}) << ", \"gate_slots_in_full_words\": " <<
                    (fullWords * activityWordBits - std::accumulate(topPerWord.begin(), topPerWord.end(), std::size_t{}))
               << ", \"tail_top_slots\": " << tailTopSlots << ", \"tail_gate_slots\": "
               << (tailSlots - tailTopSlots)
               << "}"
               << ",\n    \"activity_slots_by_event\": {\"top\": " << topSlots << ", \"gate\": " << gateSlots << "}"
               << ",\n    \"event_detector_slots\": " << shape->eventDetectorSlots.size()
               << ",\n    \"notifications\": {\"forward_sites\": " << continuation.forwardSites
               << ", \"backward_sites\": " << continuation.backwardSites
               << ", \"forward_targets\": " << continuation.forwardTargets
               << ", \"backward_targets\": " << continuation.backwardTargets
               << ", \"leaf_filtered_writes\": " << activity.leafReaders.size()
               << ", \"again_state_candidates\": " << continuation.againStateCandidates
               << ", \"again_state_points\": " << continuation.againStateSites
               << ", \"again_boundary_candidates\": " << continuation.againBoundaryCandidates
               << ", \"again_boundary_points\": " << continuation.againBoundarySites
               << ", \"need_event_inputs\": " << activity.eventInputs.size()
               << ", \"need_event_states\": " << std::ranges::count_if(activity.states,
                    &ActivityPlan::StateRow::eventResample)
               << ", \"need_event_boundaries\": " << std::ranges::count_if(activity.values,
                    &ActivityPlan::ValueRow::eventResample)
               << ", \"reactivate_sites\": " << continuation.reactivateSites
               << ", \"observable_event_pulses\": " << activity.observableEventPulses
               << ", \"inline_accumulator_nodes\": " << accumulatorNodes
               << ", \"shared_value_publication_rows\": " << valuePublicationRows
               << ", \"shared_state_publication_rows\": " << statePublicationRows << "}"
               << ",\n    \"segmentation\": {\"boxes\": " << std::ranges::count_if(shape->nodeSegments,
                    [](const Shape::NodeSegments& segment) { return !segment.ends.empty(); })
               << ", \"leaf_segments\": " << std::accumulate(shape->nodeSegments.begin(), shape->nodeSegments.end(),
                    std::size_t{}, [](std::size_t total, const Shape::NodeSegments& segment) {
                        return total + segment.ends.size();
                    })
               << ", \"frame_fields\": " << frameFields << ", \"frame_slots\": " << frameSlots
               << ", \"largest_segment_statement_bytes\": " << largestFunctionBytes << "}"
               << "\n  }";
    }
    output << "\n}\n";
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write stage-three statistics " + path.string());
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
    const bool eventTwoLayer = schedule.partitionMode == partition::PartitionMode::EventTwoLayer;
    output << (eventTwoLayer ? "node\tevent\toperations\top_kinds\texamples\toperation_ordinals\n" :
                               "node\tkind\toperations\top_kinds\texamples\toperation_ordinals\n");
    for (std::size_t id = 0; id < schedule.nodes.size(); ++id) {
        const auto& node = schedule.nodes[id];
        output << id << '\t';
        if (eventTwoLayer) {
            output << (node.snEvent->kind == partition::EventKind::Top ? "top" : "gate");
        } else {
            const auto kind = node.kind == partition::NodeKind::Combinational ? "combinational" :
                node.kind == partition::NodeKind::Write ? "write" : "call";
            output << kind;
        }
        output << '\t' << node.members.size() << '\t';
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

class EmitPass final : public Pass {
public:
    EmitPass(std::string_view name, Options options)
        : Pass(std::string(name), std::string(name)), options_(std::move(options)) {}

    PassResult run() override
    {
        PassResult result;
        try {
            auto& source = selectGraph();
            auto* workspace = getSessionValue<event_staged::DemandWorkspace>(event_staged::demandKey(source));
            auto& graph = workspace && options_.reconstruct.empty() ? workspace->graph(source) : source;
            if (graph.metadata(simplify::importMetadata) != AttributeValue(true) ||
                graph.metadata("grhsim.model") != AttributeValue(std::string("event-staged")))
                throw std::invalid_argument("Stage three requires an imported event-staged graph");
            if (!options_.reconstruct.empty()) {
                writeReconstruction(graph, options_.reconstruct, options_.output, options_.top, options_.threads);
                result.artifacts.push_back(options_.output.string());
                return result;
            }
            const auto key = event_staged::planSessionKey(graph);
            auto* plan = getSessionValue<event_staged::SessionPlan>(key);
            if (!plan || !plan->matches(graph))
                throw std::invalid_argument("Run grhsim-partition-shape on the current checkpoint in this session first");
            if (!plan->verified)
                throw std::invalid_argument("Run grhsim-partition-verify-plan in this session first");
            if (options_.step == Step::Stats) {
                const auto operations = std::accumulate(plan->schedule.nodes.begin(), plan->schedule.nodes.end(),
                    std::size_t{}, [](std::size_t total, const partition::Node& node) {
                        return total + node.members.size();
                    });
                info(graph, "Compute operations=" + std::to_string(operations));
                if (!options_.statsOutput.empty()) {
                    writeStatsRecord(options_.statsOutput, plan->schedule, operations,
                                     plan->shape ? plan->shape->rewrites : Shape::Rewrites{},
                                     plan->local ? &*plan->local : nullptr,
                                     plan->shape ? &*plan->shape : nullptr);
                    result.artifacts.push_back(options_.statsOutput.string());
                }
            } else {
                if (!plan->skeleton)
                    throw std::invalid_argument("Run grhsim-partition-skeleton in this session first");
                if (plan->skeleton->dynamicCounts != options_.dynamicCounts)
                    throw std::invalid_argument("F54 skeleton and emit dynamic counting options must agree");
                if (plan->skeleton->sampleState != options_.sampleState)
                    throw std::invalid_argument("GRHSIM shape and emit sampling options must agree");
                if (plan->skeleton->backdoor.has_value() != options_.backdoor)
                    throw std::invalid_argument("GRHSIM shape and emit backdoor options must agree");
                if (options_.dynamicCounts) {
                    const auto path = options_.output / "dynamic-count-nodes.tsv";
                    writeDynamicCountMetadata(path, graph, plan->schedule);
                    result.artifacts.push_back(path.string());
                }
                const auto& model = *plan->skeleton;
                if ((options_.cacheGroups && options_.cacheGroups != model.cacheGroups) ||
                    (options_.groupCores && options_.groupCores != model.simThreads / model.cacheGroups))
                    throw std::invalid_argument("Emit topology differs from partition topology");
                writeModel(*plan->skeleton, options_.output, options_.threads);
                if (options_.backdoor)
                    result.artifacts.push_back((options_.output / "backdoor-index.tsv").string());
                if (options_.sampleState)
                    result.artifacts.push_back((options_.output / "sample-objects.tsv").string());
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
    if (key == "-cache-groups" && options.step == Step::Emit)
        return positive(value, options.cacheGroups);
    if (key == "-group-cores" && options.step == Step::Emit)
        return positive(value, options.groupCores);
    if (key == "-threads")
        return positive(value, options.threads);
    if (key == "-model-output" && options.step == Step::Stats) {
        options.statsOutput = value;
        return true;
    }
    if (key == "-output" && options.step == Step::Emit) {
        options.output = value;
        return true;
    }
    if (key == "-reconstruct" && options.step == Step::Emit) {
        options.reconstruct = value;
        return !value.empty();
    }
    if (key == "-dynamic-counts" && options.step == Step::Emit) {
        options.dynamicCounts = value == "1";
        return value == "0" || value == "1";
    }
    if (key == "-sample-state" && options.step == Step::Emit) {
        options.sampleState = value == "1";
        return value == "0" || value == "1";
    }
    if (key == "-backdoor" && options.step == Step::Emit) {
        options.backdoor = value == "1";
        return value == "0" || value == "1";
    }
    return false;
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
        if (separator != std::string_view::npos && separator + 1 < argument.size() &&
            seen.insert(key).second && applyOption(options, key, argument.substr(separator + 1)))
            continue;
        error = "Invalid " + std::string(name) + " option: " + std::string(argument);
        return nullptr;
    }
    if (options.step == Step::Emit && options.output.empty()) {
        error = "grhsim-emit requires -output=DIR";
        return nullptr;
    }
    return std::make_unique<EmitPass>(name, std::move(options));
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
    return makePassForStep(name, step->second, arguments, error);
}

} // namespace wolvrix::lib::transform::emit

namespace wolvrix::lib::transform::event_staged {

std::unique_ptr<core::Pass> makeEmitStatsPass(std::span<const std::string_view> arguments,
                                             std::string& error)
{
    return emit::makePassForStep(statsPassName, emit::Step::Stats, arguments, error);
}

} // namespace wolvrix::lib::transform::event_staged
