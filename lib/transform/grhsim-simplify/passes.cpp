#include "transform/grhsim-simplify/simplify.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <charconv>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;

constexpr std::string_view modelMetadata = "f54.m1.c-op";
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

constexpr std::pair<std::string_view, bool StateOptions::*> stateFlags[] = {
    {"-coalesce", &StateOptions::coalesce}, {"-self-hold", &StateOptions::selfHold},
    {"-identity", &StateOptions::identity},
    {"-invariant", &StateOptions::invariant}, {"-unread", &StateOptions::unread},
    {"-duplicate", &StateOptions::duplicate}, {"-groups", &StateOptions::groups},
};

constexpr std::pair<std::string_view, int64_t StateStats::*> stateCounters[] = {
    {"coalesce", &StateStats::coalesce}, {"mutually-exclusive", &StateStats::mutuallyExclusive},
    {"self-hold", &StateStats::selfHold}, {"identity", &StateStats::identity},
    {"invariant", &StateStats::invariant}, {"unread", &StateStats::unread},
    {"duplicate", &StateStats::duplicate}, {"groups", &StateStats::groups},
    {"grouped-writes", &StateStats::groupedWrites},
};

struct StateModel {
    double cost = 0;
    int64_t states = 0;
    int64_t writes = 0;
};

struct StateReport {
    StateModel before;
    StateModel after;
    StateStats stats;
    bool present = false;
};

StateModel measureState(const Graph& graph, std::size_t threads)
{
    StateModel model{.cost = evaluateModel(graph, threads)};
    const auto operations = graph.operations();
    constexpr std::size_t shardSize = 4096;
    std::vector<StateModel> shards((operations.size() + shardSize - 1) / shardSize);
    parallelFor(shards.size(), threads, [&](std::size_t i) {
        const auto begin = i * shardSize;
        for (const auto operation : operations.subspan(begin, std::min(shardSize, operations.size() - begin))) {
            const auto kind = graph.opKind(operation);
            shards[i].states += kind == grh::op::registerDecl || kind == grh::op::latch;
            shards[i].writes += sim::isWriter(kind);
        }
    });
    for (const auto& shard : shards) {
        model.states += shard.states;
        model.writes += shard.writes;
    }
    return model;
}

struct WriteGroupKey {
    ValueId fire;
    ValueId enable;
    bool operator==(const WriteGroupKey&) const = default;
};

struct WriteGroupHash {
    std::size_t operator()(const WriteGroupKey& key) const noexcept
    {
        return ValueIdHash{}(key.fire) * 1315423911u + ValueIdHash{}(key.enable);
    }
};

bool annotateWriteGroups(Graph& graph, std::size_t threads, bool enabled, StateStats& stats)
{
    std::vector<OperationId> writers;
    for (const auto operation : graph.operations())
        if (sim::isWriter(graph.opKind(operation))) writers.push_back(operation);

    struct Group { int64_t size = 0; int64_t id = 0; };
    std::vector<WriteGroupKey> keys(writers.size());
    std::unordered_map<WriteGroupKey, Group, WriteGroupHash> groups;
    if (enabled) {
        // Import shares normalized fire expressions. The empty fire identifies level writes.
        parallelFor(writers.size(), threads, [&](std::size_t i) {
            const auto operands = graph.opOperands(writers[i]);
            keys[i] = graph.opKind(writers[i]) == sim::op::latchWritePort
                ? WriteGroupKey{{}, operands[0]} : WriteGroupKey{operands[0], operands[1]};
        });
        for (const auto& key : keys)
            ++groups[key].size;
    }

    bool changed = false;
    for (std::size_t i = 0; i < writers.size(); ++i) {
        const auto operation = writers[i];
        const auto previous = readAttribute<int64_t>(graph, operation, writeGroupAttr);
        const auto group = groups.find(keys[i]);
        if (group == groups.end() || group->second.size < 2) {
            if (previous) changed |= graph.eraseAttr(operation, writeGroupAttr);
            continue;
        }
        auto& id = group->second.id;
        if (id == 0) id = ++stats.groups;
        ++stats.groupedWrites;
        if (previous != id) {
            graph.setAttr(operation, writeGroupAttr, id);
            changed = true;
        }
    }
    return changed;
}

std::string stateModelKey(std::string_view point, std::string_view field)
{
    return "f54.state." + std::string(point) + "." + std::string(field);
}

void publishStateModel(Graph& graph, std::string_view point, const StateModel& model)
{
    graph.setMetadata(stateModelKey(point, "c-op"), model.cost);
    graph.setMetadata(stateModelKey(point, "states"), model.states);
    graph.setMetadata(stateModelKey(point, "writes"), model.writes);
}

void accumulateStateModel(const Graph& graph, std::string_view point, StateModel& model)
{
    model.cost += std::get<double>(*graph.metadata(stateModelKey(point, "c-op")));
    model.states += std::get<int64_t>(*graph.metadata(stateModelKey(point, "states")));
    model.writes += std::get<int64_t>(*graph.metadata(stateModelKey(point, "writes")));
}

struct RoundProtection {
    bool coalescing = false;
    bool unread = false;
};

bool isUnconditionalInitialTask(const Graph& graph, OperationId operation)
{
    return graph.opKind(operation) == sim::op::systemTask &&
           readAttribute<std::string>(graph, operation, "procKind") == "initial" &&
           isAlwaysEnabled(graph, graph.opOperands(operation)[1]);
}

RoundProtection roundProtection(const Graph& graph)
{
    RoundProtection protection;
    std::vector<ValueId> eventInputs;
    bool hasDpiResult = false;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if ((kind == sim::op::dpicCall || kind == sim::op::systemTask) &&
            !readAttribute<bool>(graph, operation, "eventDriven").value_or(false)) {
            if (!isUnconditionalInitialTask(graph, operation)) return {true, true};
            // This task runs in the first round, so deleting unread state cannot delay it.
            protection.coalescing = true;
        }
        if (kind == sim::op::systemFunction && operationEffect(graph, operation) != OpEffect::Pure)
            return {true, true};
        if (kind == sim::op::dpicCall && !graph.opResults(operation).empty()) hasDpiResult = true;
        if (kind == sim::op::edgeDetect) eventInputs.push_back(graph.opOperands(operation).front());
    }
    if (!hasDpiResult) return protection;

    // Event reads the held DPI value from the preceding round.
    std::unordered_set<OperationId, OperationIdHash> seen;
    while (!eventInputs.empty()) {
        const auto producer = graph.valueDef(eventInputs.back());
        eventInputs.pop_back();
        if (!producer || !seen.insert(producer).second) continue;
        if (graph.opKind(producer) == sim::op::dpicCall) return {true, true};
        const auto operands = graph.opOperands(producer);
        eventInputs.insert(eventInputs.end(), operands.begin(), operands.end());
    }
    return protection;
}

bool optimizeState(Graph& graph, std::size_t threads, const StateOptions& options)
{
    const auto before = measureState(graph, threads);
    const auto protect = (options.coalesce || options.unread) ? roundProtection(graph) : RoundProtection{};
    StateStats stats;
    bool changed = optimizeStateWrites(graph, threads, options, protect.coalescing, stats);
    changed |= optimizeStateDeclarations(graph, threads, options, protect.unread, stats);
    const auto after = changed ? measureState(graph, threads) : before;
    changed |= annotateWriteGroups(graph, threads, options.groups, stats);
    publishStateModel(graph, "before", before);
    publishStateModel(graph, "after", after);
    for (const auto& [name, member] : stateCounters) {
        const auto key = "f54.state." + std::string(name);
        auto count = stats.*member;
        if (member != &StateStats::groups && member != &StateStats::groupedWrites)
            count += std::get<int64_t>(graph.metadata(key).value_or(int64_t{0}));
        graph.setMetadata(key, count);
    }
    return changed;
}

class StageOperation final : public OpDefination {
public:
    using Verifier = std::string (*)(const Graph&, OperationId);

    StageOperation(OperationKind kind, std::string_view name, OpEffect effect, Verifier verifier)
        : OpDefination(kind, name, "grhsim", effect, false, false), verifier_(verifier)
    {
    }

    std::string verify(const Graph& graph, OperationId operation) const override
    {
        return verifier_(graph, operation);
    }

private:
    Verifier verifier_;
};

const bool registered = [] {
    static const StageOperation unit(fixedPoint, "grhsim.fixedPoint", OpEffect::Pure, verifyFixedPoint);
    const OpDefination* definitions[] = {&unit};
    registerOpDefinations(definitions);
    return true;
}();

enum class Step { Projection, Import, Normalize, Activity, Eliminate, Share, Cheapen, State, Decode, Verify, Model };

constexpr std::pair<std::string_view, Step> steps[] = {
    {"grhsim-simplify-project-two-state", Step::Projection},
    {"grhsim-simplify-import", Step::Import}, {"grhsim-simplify-normalize", Step::Normalize},
    {"grhsim-simplify-activity", Step::Activity}, {"grhsim-simplify-eliminate", Step::Eliminate},
    {"grhsim-simplify-share", Step::Share}, {"grhsim-simplify-cheapen", Step::Cheapen},
    {"grhsim-simplify-state", Step::State}, {"grhsim-simplify-decode", Step::Decode},
    {"grhsim-simplify-verify", Step::Verify},
    {"grhsim-simplify-model", Step::Model},
};

struct Options {
    Step step;
    std::size_t threads = 1;
    bool requireModelDecrease = false;
    StateOptions state;
    std::string top;
    std::filesystem::path checkpoint;
    std::filesystem::path modelOutput;
};

bool imported(const Graph& graph)
{
    return graph.metadata(importMetadata) == AttributeValue(true);
}

bool projectTwoState(Graph& graph, std::size_t threads)
{
    if (imported(graph))
        throw std::invalid_argument("Two-state projection requires a graph before stage-one import");
    namespace grh = dialect::grh;
    const auto values = graph.values();
    const auto operations = graph.operations();
    std::vector<uint8_t> projectValue(values.size());
    std::vector<uint8_t> projectState(operations.size());
    parallelFor(values.size(), threads, [&](std::size_t i) {
        projectValue[i] = graph.valueType(values[i]) == ValueType::Logic &&
                          graph.valueDomain(values[i]) == LogicDomain::FourState;
    });
    parallelFor(operations.size(), threads, [&](std::size_t i) {
        const auto kind = graph.opKind(operations[i]);
        if (kind == grh::op::registerDecl || kind == grh::op::latch) {
            const auto type = grh::stateLogicalType(graph, operations[i]);
            projectState[i] = type.kind == ValueType::Logic && type.domain == LogicDomain::FourState;
        }
    });
    bool changed = false;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (projectValue[i]) {
            auto type = graph.valueLogicalType(values[i]);
            type.domain = LogicDomain::TwoState;
            graph.setValueLogicalType(values[i], type);
            changed = true;
        }
    }
    for (std::size_t i = 0; i < operations.size(); ++i) {
        if (projectState[i]) {
            auto type = grh::stateLogicalType(graph, operations[i]);
            type.domain = LogicDomain::TwoState;
            grh::setStateLogicalType(graph, operations[i], type);
            changed = true;
        }
    }
    return changed;
}

bool publishModel(Graph& graph, double cost)
{
    if (graph.metadata(modelMetadata) == AttributeValue(cost) &&
        graph.metadata("f54.m1.version") == AttributeValue(std::string(modelVersion)) &&
        graph.metadata("f54.m1.unit-cost") == AttributeValue(unitCost) &&
        graph.metadata("f54.m1.default-activity") == AttributeValue(defaultActivity))
        return false;
    graph.setMetadata(modelMetadata, cost);
    graph.setMetadata("f54.m1.version", std::string(modelVersion));
    graph.setMetadata("f54.m1.unit-cost", unitCost);
    graph.setMetadata("f54.m1.default-activity", defaultActivity);
    return true;
}

void writeModel(const std::filesystem::path& path, double cost, std::size_t operationCount,
                std::size_t fixedPointCount,
                const std::array<std::array<int64_t, 2>, assemblyRewriteNames.size()>& assemblyRewrites,
                const std::array<int64_t, readRewriteNames.size()>& readRewrites,
                const StateReport& state)
{
    if (!path.parent_path().empty())
        std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path);
    output.imbue(std::locale::classic());
    output << std::setprecision(17)
           << "{\n  \"version\": \"" << modelVersion
           << "\",\n  \"formula\": \"sum(activity * unit_cost)\",\n  \"default_activity\": " << defaultActivity
           << ",\n  \"unit_cost\": " << unitCost << ",\n  \"operation_count\": " << operationCount
           << ",\n  \"fixed_point_count\": " << fixedPointCount
           << ",\n  \"c_op\": " << cost;
    if (std::ranges::any_of(assemblyRewrites, [](const auto& count) { return count[0] != 0; })) {
        output << ",\n  \"assembly_rewrites\": {";
        for (std::size_t i = 0; i < assemblyRewrites.size(); ++i) {
            output << (i == 0 ? "\n" : ",\n") << "    \"" << assemblyRewriteNames[i]
                   << "\": {\"matches\": " << assemblyRewrites[i][0]
                   << ", \"removed_operations\": " << assemblyRewrites[i][1] << "}";
        }
        output << "\n  }";
    }
    if (std::ranges::any_of(readRewrites, [](int64_t count) { return count != 0; })) {
        output << ",\n  \"read_rewrites\": {";
        for (std::size_t i = 0; i < readRewrites.size(); ++i)
            output << (i == 0 ? "\n" : ",\n") << "    \"" << readRewriteNames[i] << "\": " << readRewrites[i];
        output << "\n  }";
    }
    if (state.present) {
        output << ",\n  \"state\": {";
        const auto writePoint = [&](std::string_view point, const StateModel& measurement) {
            output << "\n    \"" << point << "\": {\"c_op\": " << measurement.cost
                   << ", \"state_count\": " << measurement.states
                   << ", \"write_count\": " << measurement.writes << "},";
        };
        writePoint("before", state.before);
        writePoint("after", state.after);
        output << "\n    \"matches\": {";
        bool first = true;
        for (const auto& [name, member] : stateCounters) {
            output << (first ? "\n" : ",\n") << "      \"" << name << "\": " << state.stats.*member;
            first = false;
        }
        output << "\n    }\n  }";
    }
    output << "\n}\n";
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write stage-one model to " + path.string());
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
            auto selected = selectGraphs();
            double totalCost = 0.0;
            std::size_t operations = 0;
            std::size_t fixedPoints = 0;
            std::array<std::array<int64_t, 2>, assemblyRewriteNames.size()> assemblyRewrites{};
            std::array<int64_t, readRewriteNames.size()> readRewrites{};
            StateReport state;
            for (auto* graph : selected) {
                if (options_.step == Step::Projection) {
                    result.changed |= projectTwoState(*graph, options_.threads);
                    continue;
                }
                if (options_.step == Step::Import) {
                    result.changed |= importGraph(*graph, options_.threads);
                    continue;
                }
                if (!imported(*graph))
                    throw std::runtime_error("Stage-one import is required for " + graph->symbol());
                switch (options_.step) {
                    case Step::Normalize:
                        result.changed |= normalizeGraph(*graph, options_.threads);
                        break;
                    case Step::Activity:
                        result.changed |= annotateActivity(*graph, options_.threads);
                        break;
                    case Step::Eliminate:
                        result.changed |= eliminateGraph(*graph, options_.threads, options_.requireModelDecrease);
                        break;
                    case Step::Share:
                        result.changed |= shareGraph(*graph, options_.threads);
                        break;
                    case Step::Cheapen:
                        result.changed |= cheapenGraph(*graph, options_.threads);
                        break;
                    case Step::State:
                        result.changed |= optimizeState(*graph, options_.threads, options_.state);
                        break;
                    case Step::Decode: {
                        result.changed |= annotateDecodeFamilies(*graph);
                        const auto count = std::get<int64_t>(graph->metadata(decodeFamilyCountMetadata).value_or(int64_t{0}));
                        const auto comparisons = std::get<int64_t>(
                            graph->metadata(decodeComparisonCountMetadata).value_or(int64_t{0}));
                        info(*graph, "stage-one decoder families=" + std::to_string(count) +
                                     " comparisons=" + std::to_string(comparisons));
                        break;
                    }
                    case Step::Verify:
                        for (const auto& issue : verifyGraph(*graph, options_.threads)) {
                            error(*graph, issue);
                            result.failed = true;
                        }
                        break;
                    case Step::Model: {
                        const auto cost = evaluateModel(*graph, options_.threads);
                        result.changed |= publishModel(*graph, cost);
                        totalCost += cost;
                        operations += graph->operations().size();
                        if (!options_.modelOutput.empty()) {
                            fixedPoints += std::ranges::count_if(graph->operations(), [&](OperationId op) {
                                return graph->opKind(op) == fixedPoint;
                            });
                            for (std::size_t i = 0; i < assemblyRewrites.size(); ++i) {
                                const auto prefix = "f54.r14." + std::string(assemblyRewriteNames[i]);
                                assemblyRewrites[i][0] += std::get<int64_t>(
                                    graph->metadata(prefix + ".matches").value_or(int64_t{0}));
                                assemblyRewrites[i][1] += std::get<int64_t>(
                                    graph->metadata(prefix + ".removed-operations").value_or(int64_t{0}));
                            }
                            for (std::size_t i = 0; i < readRewrites.size(); ++i)
                                readRewrites[i] += std::get<int64_t>(graph->metadata(
                                    "f54.read." + std::string(readRewriteNames[i])).value_or(int64_t{0}));
                            if (graph->metadata(stateModelKey("before", "c-op"))) {
                                state.present = true;
                                accumulateStateModel(*graph, "before", state.before);
                                accumulateStateModel(*graph, "after", state.after);
                                for (const auto& [key, member] : stateCounters)
                                    state.stats.*member += std::get<int64_t>(*graph->metadata(
                                        "f54.state." + std::string(key)));
                            }
                        }
                        info(*graph, std::string(modelVersion) + " C_op=" + std::to_string(cost));
                        break;
                    }
                    case Step::Projection:
                    case Step::Import:
                        break;
                }
            }
            if (!result.failed && !options_.checkpoint.empty()) {
                std::vector<std::string> tops;
                for (auto* graph : selected) {
                    result.changed |= publishModel(*graph, evaluateModel(*graph, options_.threads));
                    tops.push_back(graph->symbol());
                }
                writeCheckpoint(design(), std::move(tops), options_.checkpoint);
                result.artifacts.push_back(options_.checkpoint.string());
            }
            if (!options_.modelOutput.empty()) {
                writeModel(options_.modelOutput, totalCost, operations, fixedPoints, assemblyRewrites, readRewrites, state);
                result.artifacts.push_back(options_.modelOutput.string());
            }
        } catch (const std::exception& exception) {
            error(exception.what());
            result.failed = true;
        }
        return result;
    }

private:
    std::vector<Graph*> selectGraphs()
    {
        if (!options_.top.empty()) {
            auto* graph = design().findGraph(options_.top);
            if (!graph)
                throw std::runtime_error("Unknown stage-one top " + options_.top);
            return {graph};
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

    Options options_;
};
} // namespace

void writeCheckpoint(const core::Design& design, std::vector<std::string> tops,
                     const std::filesystem::path& path)
{
    StoreOptions options;
    options.outputDir = path.parent_path().string();
    options.outputFilename = path.filename().string();
    options.topOverrides = std::move(tops);
    options.emitSourceLocations = true;
    StoreDiagnostics diagnostics;
    if (!StoreJson(&diagnostics).store(design, options).success) {
        std::string message = "Cannot write F54 checkpoint to " + path.string();
        for (const auto& entry : diagnostics.messages())
            message += ": " + entry.message;
        throw std::runtime_error(message);
    }
}

std::unique_ptr<core::Pass> makeSimplifyPass(std::string_view name,
                                           std::span<const std::string_view> arguments,
                                           std::string& error)
{
    const auto step = std::ranges::find_if(steps, [name](const auto& entry) { return entry.first == name; });
    if (step == std::end(steps)) {
        error = "Unknown stage-one pass: " + std::string(name);
        return nullptr;
    }
    Options options{.step = step->second};
    std::unordered_set<std::string_view> seen;
    for (const auto argument : arguments) {
        const auto separator = argument.find('=');
        const auto key = argument.substr(0, separator);
        const auto value = separator == std::string_view::npos ? std::string_view{} : argument.substr(separator + 1);
        if (argument == "-require-model-decrease" && options.step == Step::Eliminate && seen.insert(key).second) {
            options.requireModelDecrease = true;
            continue;
        }
        if (!value.empty() && seen.insert(key).second) {
            if (options.step == Step::State && (value == "0" || value == "1")) {
                const auto flag = std::ranges::find_if(stateFlags, [key](const auto& entry) {
                    return entry.first == key;
                });
                if (flag != std::end(stateFlags)) {
                    options.state.*flag->second = value == "1";
                    continue;
                }
            }
            if (key == "-top") {
                options.top = value;
                continue;
            }
            if (key == "-threads") {
                const auto end = value.data() + value.size();
                const auto result = std::from_chars(value.data(), end, options.threads);
                if (result.ec == std::errc{} && result.ptr == end && options.threads > 0)
                    continue;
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
    return std::make_unique<StagePass>(name, std::move(options));
}

} // namespace wolvrix::lib::transform::simplify
