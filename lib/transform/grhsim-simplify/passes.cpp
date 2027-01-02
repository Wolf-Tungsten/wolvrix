#include "transform/grhsim-simplify/simplify.hpp"

#include "../grhsim-stats.hpp"
#include "state-index.hpp"
#include "sweep-analysis.hpp"
#include "core/attributes.hpp"
#include "core/detail/allocator.hpp"
#include "core/op_definition.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <locale>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;

constexpr std::string_view statsVersion = "grhsim-simplify-stats-v1";
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

constexpr std::pair<std::string_view, bool StateOptions::*> stateFlags[] = {
    {"-bitplanes", &StateOptions::bitplanes},
    {"-coalesce", &StateOptions::coalesce}, {"-self-hold", &StateOptions::selfHold},
    {"-identity", &StateOptions::identity},
    {"-invariant", &StateOptions::invariant}, {"-unread", &StateOptions::unread},
    {"-duplicate", &StateOptions::duplicate}, {"-groups", &StateOptions::groups},
    {"-split-arrays", &StateOptions::splitArrays}, {"-pack-narrow", &StateOptions::packNarrow},
    {"-unread-pairs", &StateOptions::unreadPairs},
};

constexpr std::pair<std::string_view, int64_t StateStats::*> stateCounters[] = {
    {"coalesce", &StateStats::coalesce}, {"mutually-exclusive", &StateStats::mutuallyExclusive},
    {"self-hold", &StateStats::selfHold}, {"identity", &StateStats::identity},
    {"invariant", &StateStats::invariant}, {"unread", &StateStats::unread},
    {"duplicate", &StateStats::duplicate}, {"groups", &StateStats::groups},
    {"grouped-writes", &StateStats::groupedWrites},
    {"split-arrays", &StateStats::splitArrays}, {"split-array-leaves", &StateStats::splitArrayLeaves},
    {"unread-pairs", &StateStats::unreadPairs},
};

struct StateCounts {
    int64_t states = 0;
    int64_t writes = 0;
    bool hasLatch = false;
};

struct StateReport {
    StateCounts before;
    StateCounts after;
    StateStats stats;
    int64_t planes = 0;
    int64_t planeFields = 0;
    bool present = false;
};

StateCounts countState(const StateIndex::Rows& rows)
{
    return {rows.declarations, static_cast<int64_t>(rows.writers.size()), rows.hasLatch};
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

bool annotateWriteGroups(Graph& graph, std::size_t threads, bool enabled, StateStats& stats,
                         std::span<const OperationId> writers)
{
    struct Group { int64_t size = 0; int64_t id = 0; };
    std::vector<WriteGroupKey> keys(writers.size());
    std::unordered_map<WriteGroupKey, Group, WriteGroupHash> groups;
    if (enabled) {
        groups.reserve(writers.size());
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

std::string stateCountKey(std::string_view point, std::string_view field)
{
    return "grhsim.simplify.state." + std::string(point) + "." + std::string(field);
}

void publishStateCounts(Graph& graph, std::string_view point, const StateCounts& counts)
{
    graph.setMetadata(stateCountKey(point, "states"), counts.states);
    graph.setMetadata(stateCountKey(point, "writes"), counts.writes);
}

void accumulateStateCounts(const Graph& graph, std::string_view point, StateCounts& counts)
{
    counts.states += std::get<int64_t>(*graph.metadata(stateCountKey(point, "states")));
    counts.writes += std::get<int64_t>(*graph.metadata(stateCountKey(point, "writes")));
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

RoundProtection roundProtection(const Graph& graph, std::span<const OperationId> events)
{
    RoundProtection protection;
    std::vector<ValueId> eventInputs;
    bool hasDpiResult = false;
    for (const auto operation : events) {
        const auto kind = graph.opKind(operation);
        // Stateless functions cannot observe an extra settling round. Their
        // held results can still feed a clock, so retain the event check below.
        const bool observableDpi = kind == sim::op::dpicCall &&
            !readAttribute<bool>(graph, operation, "grhsim.stateless").value_or(false);
        if ((kind == sim::op::systemTask || observableDpi) &&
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
    StateOptions effective = options;
    if (graph.metadata("grhsim.bitplane.order").has_value()) {
        // Logical dump order is frozen after bitplane transposition; disallow subsequent
        // state-removing or state-splitting rewrites that would orphan recorded logical names.
        for (const auto& [key, member] : stateFlags) {
            (void)key;
            if (member == &StateOptions::groups) continue;
            effective.*member = false;
        }
    }
    if (std::ranges::none_of(stateFlags, [&](const auto& flag) { return effective.*flag.second; })) return false;
    StateIndex index;
    const auto scan = [&]() -> const StateIndex::Rows& { return index.scan(graph, threads); };
    const auto before = countState(scan());
    StateStats stats;
    bool changed = false;
    for (unsigned round = 0; round < 16; ++round) {
        const bool split = splitStateArrays(graph, effective, stats, threads, index);
        const auto protect = (effective.coalesce || effective.unread)
            ? roundProtection(graph, scan().events) : RoundProtection{};
        // None of the state rewrites can introduce a latch declaration.
        const bool gates = before.hasLatch && foldClockGates(graph, effective, stats, scan().operations);
        const bool writes = optimizeStateWrites(graph, threads, effective, protect.coalescing, stats, scan().writers);
        const bool declarations = optimizeStateDeclarations(graph, threads, effective, protect.unread, stats, index);
        changed |= split || gates || writes || declarations;
        if (!split && !gates && !declarations) break;
        // A deep gate tree can outlive the general state iteration budget.
        // Each extra step removes at least one latch and creates none.
        if (round == 15 && gates) {
            while (foldClockGates(graph, effective, stats, scan().operations)) {}
        }
    }
    if (effective.bitplanes && !before.hasLatch && !roundProtection(graph, scan().events).unread)
        changed |= transposeBitPlanes(graph, threads, effective.keepDeclared);
    if (effective.packNarrow)
        changed |= packNarrowStates(graph, threads, effective.keepDeclared, index);
    const auto after = countState(scan());
    changed |= annotateWriteGroups(graph, threads, effective.groups, stats, scan().writers);
    publishStateCounts(graph, "before", before);
    publishStateCounts(graph, "after", after);
    for (const auto& [name, member] : stateCounters) {
        const auto key = "grhsim.simplify.state." + std::string(name);
        auto count = stats.*member;
        if (member != &StateStats::groups && member != &StateStats::groupedWrites)
            count += std::get<int64_t>(graph.metadata(key).value_or(int64_t{0}));
        graph.setMetadata(key, count);
    }
    return changed;
}

class FixedPointOperation final : public OpDefination {
public:
    using Verifier = std::string (*)(const Graph&, OperationId);

    FixedPointOperation(OperationKind kind, std::string_view name, OpEffect effect, Verifier verifier)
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
    static const FixedPointOperation unit(fixedPoint, "grhsim.fixedPoint", OpEffect::Pure, verifyFixedPoint);
    const OpDefination* definitions[] = {&unit};
    registerOpDefinations(definitions);
    return true;
}();

enum class Step { Projection, Import, Normalize, Eliminate, Share, Cheapen, Canonical, Assembly, Priority, WordMatch, P8Factor, P8Interval, P8Boolean, P8Hold, P8Slice, State, Verify, Stats };

constexpr std::pair<std::string_view, Step> steps[] = {
    {"grhsim-simplify-two-state-map", Step::Projection},
    {"grhsim-simplify-import", Step::Import}, {"grhsim-simplify-normalize", Step::Normalize},
    {"grhsim-simplify-fold", Step::Eliminate},
    {"grhsim-simplify-share", Step::Share}, {"grhsim-simplify-cheapen", Step::Cheapen},
    {"grhsim-simplify-canonical", Step::Canonical},
    {"grhsim-simplify-assembly", Step::Assembly},
    {"grhsim-simplify-priority", Step::Priority},
    {"grhsim-simplify-wordmatch", Step::WordMatch},
    {"grhsim-simplify-p8-factor", Step::P8Factor},
    {"grhsim-simplify-p8-interval", Step::P8Interval},
    {"grhsim-simplify-p8-boolean", Step::P8Boolean},
    {"grhsim-simplify-p8-hold", Step::P8Hold},
    {"grhsim-simplify-p8-slice", Step::P8Slice},
    {"grhsim-simplify-state", Step::State},
    {"grhsim-simplify-verify", Step::Verify},
};

struct Options {
    Step step;
    bool fourState = false;
    bool randomizeUninitialized = false;
    bool randomizeInitialX = false;
    bool packedLogic = false;
    std::string variant;
    std::size_t threads = 1;
    bool requireDeadOperation = false;
    bool compactSparse = false;
    bool columns = false;
    bool tables = false;
    bool allGraphs = false;
    bool simplifyLeaves = false;
    bool pruneLocal = false;
    StateOptions state;
    CanonicalOptions canonical;
    WordMatchOptions wordMatch;
    P8FactorOptions p8Factor;
    P8IntervalOptions p8Interval;
    P8BooleanOptions p8Boolean;
    P8HoldOptions p8Hold;
    P8SliceOptions p8Slice;
    std::string top;
    std::filesystem::path checkpoint;
    std::filesystem::path statsOutput;
};

bool imported(const Graph& graph)
{
    return graph.metadata(importMetadata) == AttributeValue(true);
}


void writeStats(const std::filesystem::path& path, std::size_t operationCount,
                std::size_t fixedPointCount,
                const std::array<std::array<int64_t, 2>, assemblyRewriteNames.size()>& assemblyRewrites,
                const std::array<int64_t, readRewriteNames.size()>& readRewrites,
                const StateReport& state)
{
    if (!path.parent_path().empty())
        std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path);
    output.imbue(std::locale::classic());
    output << "{\n  \"version\": \"" << statsVersion
           << "\",\n  \"operation_count\": " << operationCount
           << ",\n  \"fixed_point_count\": " << fixedPointCount;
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
        const auto writePoint = [&](std::string_view point, const StateCounts& counts) {
            output << "\n    \"" << point << "\": {\"state_count\": " << counts.states
                   << ", \"write_count\": " << counts.writes << "},";
        };
        writePoint("before", state.before);
        writePoint("after", state.after);
        output << "\n    \"matches\": {";
        if (state.planes)
            output << "\n      \"bitplanes\": " << state.planes
                   << ",\n      \"bitplane-fields\": " << state.planeFields;
        bool first = !state.planes;
        for (const auto& [name, member] : stateCounters) {
            output << (first ? "\n" : ",\n") << "      \"" << name << "\": " << state.stats.*member;
            first = false;
        }
        output << "\n    }\n  }";
    }
    output << "\n}\n";
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write stage-one statistics to " + path.string());
}

class SimplifyPass final : public Pass {
public:
    SimplifyPass(std::string_view name, Options options)
        : Pass(std::string(name), std::string(name)), options_(std::move(options))
    {
    }

    PassResult run() override
    {
        PassResult result;
        try {
            auto selected = selectGraphs();
            std::size_t operations = 0;
            std::size_t fixedPoints = 0;
            std::array<std::array<int64_t, 2>, assemblyRewriteNames.size()> assemblyRewrites{};
            std::array<int64_t, readRewriteNames.size()> readRewrites{};
            StateReport state;
            const bool keepDeclared = keepDeclaredSymbols();
            auto stateOptions = options_.state;
            stateOptions.keepDeclared = keepDeclared;
            for (auto* graph : selected) {
                if (options_.step == Step::Projection) {
                    if (imported(*graph))
                        throw std::invalid_argument("Two-state mapping requires a graph before stage-one import");
                    const bool simplifyLeaf = options_.simplifyLeaves && !keepDeclared && graph->localCyclesChecked();
                    if (options_.pruneLocal && !keepDeclared && graph->localCyclesChecked() &&
                        !graph->semanticTree() && graph->findMetadata("firrtl.version")) {
                        const auto before = graph->operations().size();
                        if (eliminateDeadCode(*graph, 1, true, true)) {
                            result.changed = true;
                            if (before > 2 * graph->operations().size()) graph->compactForRewrite();
                        }
                    }
                    result.changed |= options_.fourState ?
                        mapFourState(*graph, options_.variant,
                                     options_.randomizeInitialX ? PowerUp::ResidualX :
                                     options_.randomizeUninitialized ? PowerUp::Uninitialized : PowerUp::Default,
                                     options_.packedLogic, options_.threads) :
                        projectTwoState(*graph, options_.threads);
                    if (simplifyLeaf)
                        result.changed |= simplifyCombinationalLeaf(*graph);
                    continue;
                }
                if (options_.step == Step::Import) {
                    result.changed |= importGraph(*graph, options_.threads);
                    core::detail::collectAfterLargePhase(graph->operations().size());
                    continue;
                }
                if (!imported(*graph))
                    throw std::runtime_error("Stage-one import is required for " + graph->symbol());
                switch (options_.step) {
                    case Step::Normalize:
                        result.changed |= normalizeGraph(*graph, options_.threads);
                        break;
                    case Step::Eliminate:
                    case Step::Share:
                    case Step::Cheapen: {
                        constexpr auto key = "grhsim.simplify.sweep";
                        SweepAnalysis analysis(*graph, keepDeclared);
                        if (auto* cached = getSessionValue<SweepAnalysis>(key)) {
                            if (cached->matches(*graph, keepDeclared)) analysis = std::move(*cached);
                            eraseSessionValue(key);
                        }
                        bool changed;
                        if (options_.step == Step::Eliminate)
                            changed = eliminateGraph(*graph, options_.threads, options_.requireDeadOperation,
                                                     keepDeclared, analysis);
                        else if (options_.step == Step::Share)
                            changed = shareGraph(*graph, options_.threads, keepDeclared, analysis);
                        else {
                            changed = cheapenGraph(*graph, options_.threads, keepDeclared, analysis);
                            const auto live = graph->operations();
                            if (changed && options_.compactSparse && !live.empty() && live.back().index > 2 * live.size())
                                graph->compactForRewrite();
                        }
                        if (!changed && options_.step != Step::Cheapen && analysis.matches(*graph, keepDeclared))
                            setSessionValue(key, std::move(analysis));
                        result.changed |= changed;
                        break;
                    }
                    case Step::Canonical:
                        result.changed |= canonicalizeGraph(*graph, options_.threads, keepDeclared, options_.canonical);
                        break;
                    case Step::Assembly:
                        if (options_.tables) {
                            result.changed |= packDecoderTables(*graph, options_.threads, keepDeclared);
                            break;
                        }
                        result.changed |= rewriteExtendedAssemblies(*graph, options_.threads, keepDeclared, options_.columns);
                        break;
                    case Step::Priority:
                        result.changed |= eliminateExclusivePriorityMasks(*graph, options_.threads, keepDeclared);
                        break;
                    case Step::WordMatch:
                        result.changed |= rewriteWordMatches(*graph, options_.threads, keepDeclared, options_.wordMatch);
                        break;
                    case Step::P8Factor:
                        result.changed |= factorPredicateRectangles(*graph, options_.threads, keepDeclared, options_.p8Factor);
                        break;
                    case Step::P8Interval:
                        result.changed |= simplifyUnsignedIntervals(*graph, options_.threads, keepDeclared, options_.p8Interval);
                        break;
                    case Step::P8Boolean:
                        result.changed |= simplifyP8Boolean(*graph, options_.threads, keepDeclared, options_.p8Boolean);
                        break;
                    case Step::P8Hold:
                        result.changed |= simplifySparseHolds(*graph, options_.threads, keepDeclared, options_.p8Hold);
                        break;
                    case Step::P8Slice:
                        result.changed |= simplifySliceReassembly(*graph, options_.threads, keepDeclared, options_.p8Slice);
                        break;
                    case Step::State:
                        result.changed |= optimizeState(*graph, options_.threads, stateOptions);
                        break;
                    case Step::Verify:
                        core::detail::collectAfterLargePhase(graph->operations().size());
                        for (const auto& issue : verifyGraph(*graph, options_.threads)) {
                            error(*graph, issue);
                            result.failed = true;
                        }
                        break;
                    case Step::Stats: {
                        operations += graph->operations().size();
                        if (!options_.statsOutput.empty()) {
                            fixedPoints += std::ranges::count_if(graph->operations(), [&](OperationId op) {
                                return graph->opKind(op) == fixedPoint;
                            });
                            for (std::size_t i = 0; i < assemblyRewrites.size(); ++i) {
                                const auto prefix = "grhsim.simplify.assembly." + std::string(assemblyRewriteNames[i]);
                                assemblyRewrites[i][0] += std::get<int64_t>(
                                    graph->metadata(prefix + ".matches").value_or(int64_t{0}));
                                assemblyRewrites[i][1] += std::get<int64_t>(
                                    graph->metadata(prefix + ".removed-operations").value_or(int64_t{0}));
                            }
                            for (std::size_t i = 0; i < readRewrites.size(); ++i)
                                readRewrites[i] += std::get<int64_t>(graph->metadata(
                                    "grhsim.simplify.read." + std::string(readRewriteNames[i])).value_or(int64_t{0}));
                            if (graph->metadata(stateCountKey("before", "states"))) {
                                state.present = true;
                                state.planes += std::get<int64_t>(graph->metadata("grhsim.bitplane.count").value_or(int64_t{}));
                                state.planeFields += std::get<int64_t>(graph->metadata("grhsim.bitplane.fields").value_or(int64_t{}));
                                accumulateStateCounts(*graph, "before", state.before);
                                accumulateStateCounts(*graph, "after", state.after);
                                for (const auto& [key, member] : stateCounters)
                                    state.stats.*member += std::get<int64_t>(graph->metadata(
                                        "grhsim.simplify.state." + std::string(key)).value_or(int64_t{0}));
                            }
                        }
                        info(*graph, "stage-one operations=" + std::to_string(graph->operations().size()));
                        break;
                    }
                    case Step::Projection:
                    case Step::Import:
                        break;
                }
            }
            if (!result.failed && !options_.checkpoint.empty()) {
                std::vector<std::string> tops;
                for (auto* graph : selected)
                    tops.push_back(graph->symbol());
                writeCheckpoint(design(), std::move(tops), options_.checkpoint);
                result.artifacts.push_back(options_.checkpoint.string());
            }
            if (!options_.statsOutput.empty()) {
                writeStats(options_.statsOutput, operations, fixedPoints, assemblyRewrites, readRewrites, state);
                result.artifacts.push_back(options_.statsOutput.string());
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
        if (options_.allGraphs) return graphs();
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
std::unique_ptr<Pass> makePassForStep(std::string_view name, Step step,
                                      std::span<const std::string_view> arguments,
                                      std::string& error)
{
    Options options{.step = step};
    const auto applyWordMatchMode = [](WordMatchOptions& wm, std::string_view mode) -> bool {
        if (mode == "off") {
            wm.enabled = false;
            return true;
        }
        if (mode == "region") {
            wm.enabled = true;
            wm.sharing = WordMatchSharing::Region;
            wm.concatReduce = false;
            wm.prefixFactor = false;
            wm.andLift = true;
            wm.cubeMin = true;
            wm.boundarySafe = false;
            return true;
        }
        if (mode == "safe") {
            wm.enabled = true;
            wm.sharing = WordMatchSharing::Region;
            wm.concatReduce = false;
            wm.prefixFactor = false;
            wm.andLift = true;
            wm.cubeMin = false;
            wm.boundarySafe = true;
            return true;
        }
        if (mode == "legacy") {
            wm.enabled = true;
            wm.sharing = WordMatchSharing::Global;
            wm.concatReduce = true;
            wm.prefixFactor = true;
            wm.andLift = true;
            wm.cubeMin = true;
            wm.boundarySafe = false;
            return true;
        }
        return false;
    };
    std::unordered_set<std::string_view> seen;
    for (const auto argument : arguments) {
        const auto separator = argument.find('=');
        const auto key = argument.substr(0, separator);
        const auto value = separator == std::string_view::npos ? std::string_view{} : argument.substr(separator + 1);
        if (argument == "-all-graphs" && options.step == Step::Projection && seen.insert(key).second) {
            options.allGraphs = true;
            continue;
        }
        if (argument == "-simplify-leaves" && options.step == Step::Projection && seen.insert(key).second) {
            options.simplifyLeaves = true;
            continue;
        }
        if (argument == "-prune-local" && options.step == Step::Projection && seen.insert(key).second) {
            options.pruneLocal = true;
            continue;
        }
        if (argument == "-tables" && options.step == Step::Assembly && seen.insert(key).second) {
            options.tables = true;
            continue;
        }
        if (argument == "-columns" && options.step == Step::Assembly && seen.insert(key).second) {
            options.columns = true;
            continue;
        }
        if (argument == "-compact-sparse" && options.step == Step::Cheapen && seen.insert(key).second) {
            options.compactSparse = true;
            continue;
        }
        if (argument == "-require-dead-operation" && options.step == Step::Eliminate && seen.insert(key).second) {
            options.requireDeadOperation = true;
            continue;
        }
        if (!value.empty() && seen.insert(key).second) {
            if (options.step == Step::Projection && key == "-packed-logic" && (value == "1" || value == "0")) {
                options.packedLogic = value == "1";
                continue;
            }
            if (options.step == Step::Projection && key == "-randomize-initial-x" &&
                (value == "1" || value == "0")) {
                options.randomizeInitialX = value == "1";
                continue;
            }
            if (options.step == Step::Projection && key == "-randomize-uninitialized" &&
                (value == "1" || value == "0")) {
                options.randomizeUninitialized = value == "1";
                continue;
            }
            if (options.step == Step::Projection && key == "-guarded-variant" &&
                (value == "fast" || value == "fallback")) {
                options.variant = value;
                continue;
            }
            if (options.step == Step::Projection && key == "-logic-domain" &&
                (value == "2state" || value == "4state")) {
                options.fourState = value == "4state";
                continue;
            }
            if (options.step == Step::State && (value == "0" || value == "1")) {
                const auto flag = std::ranges::find_if(stateFlags, [key](const auto& entry) {
                    return entry.first == key;
                });
                if (flag != std::end(stateFlags)) {
                    options.state.*flag->second = value == "1";
                    continue;
                }
            }
            if (options.step == Step::Canonical && key == "-balance-mux" && (value == "0" || value == "1")) {
                options.canonical.balanceMux = value == "1";
                continue;
            }
            if (options.step == Step::P8Interval && (value == "0" || value == "1")) {
                if (key == "-unit") { options.p8Interval.unitIntervals = value == "1"; continue; }
                if (key == "-modular") { options.p8Interval.modularRanges = value == "1"; continue; }
                if (key == "-preserve-histogram") { options.p8Interval.preserveHistogram = value == "1"; continue; }
            }
            if (options.step == Step::P8Boolean && (value == "0" || value == "1")) {
                if (key == "-implication") { options.p8Boolean.compositeImplication = value == "1"; continue; }
                if (key == "-known-nonzero") { options.p8Boolean.knownNonzero = value == "1"; continue; }
                if (key == "-mux-factor") { options.p8Boolean.muxFactor = value == "1"; continue; }
                if (key == "-resub6") { options.p8Boolean.resub6 = value == "1"; continue; }
                if (key == "-nested-mux") { options.p8Boolean.nestedMux = value == "1"; continue; }
                if (key == "-bit-mask") { options.p8Boolean.bitMask = value == "1"; continue; }
            }
            if (options.step == Step::P8Hold) {
                if (value == "0" || value == "1") {
                    if (key == "-h1") { options.p8Hold.h1 = value == "1"; continue; }
                    if (key == "-h23") { options.p8Hold.h23 = value == "1"; continue; }
                    if (key == "-preserve-histogram") { options.p8Hold.preserveHistogram = value == "1"; continue; }
                    if (key == "-wide-only") { options.p8Hold.wideOnly = value == "1"; continue; }
                    if (key == "-skip-perf") { options.p8Hold.skipPerf = value == "1"; continue; }
                }
                if (key == "-max-overrides") {
                    uint32_t parsed = 0;
                    const auto res = std::from_chars(value.data(), value.data() + value.size(), parsed);
                    if (res.ec == std::errc{} && res.ptr == value.data() + value.size() && parsed <= 4) {
                        options.p8Hold.maxOverrides = parsed;
                        continue;
                    }
                }
            }
            if (options.step == Step::P8Slice && (value == "0" || value == "1")) {
                if (key == "-full") { options.p8Slice.fullReassembly = value == "1"; continue; }
                if (key == "-partial") { options.p8Slice.partialRunFusion = value == "1"; continue; }
                if (key == "-slice-collapse") { options.p8Slice.sliceCollapse = value == "1"; continue; }
            }
            if (options.step == Step::P8Factor) {
                std::size_t parsed = 0;
                const auto res = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (res.ec == std::errc{} && res.ptr == value.data() + value.size()) {
                    if (key == "-min-products" && parsed >= 2) { options.p8Factor.minProducts = parsed; continue; }
                    if (key == "-max-products" && parsed >= 2) { options.p8Factor.maxProducts = parsed; continue; }
                    if (key == "-min-saving-percent" && parsed <= 100) { options.p8Factor.minSavingPercent = parsed; continue; }
                    if (key == "-min-net-removed") { options.p8Factor.minNetRemoved = parsed; continue; }
                }
            }
            if (options.step == Step::WordMatch) {
                if (key == "-mode" && applyWordMatchMode(options.wordMatch, value)) continue;
                if (key == "-sharing") {
                    if (value == "global") {
                        options.wordMatch.sharing = WordMatchSharing::Global;
                        continue;
                    }
                    if (value == "region") {
                        options.wordMatch.sharing = WordMatchSharing::Region;
                        continue;
                    }
                    if (value == "private") {
                        options.wordMatch.sharing = WordMatchSharing::Private;
                        continue;
                    }
                }
                if (value == "0" || value == "1") {
                    if (key == "-concat-reduce") {
                        options.wordMatch.concatReduce = value == "1";
                        continue;
                    }
                    if (key == "-prefix-factor") {
                        options.wordMatch.prefixFactor = value == "1";
                        continue;
                    }
                    if (key == "-and-lift") {
                        options.wordMatch.andLift = value == "1";
                        continue;
                    }
                    if (key == "-cube-min") {
                        options.wordMatch.cubeMin = value == "1";
                        continue;
                    }
                    if (key == "-boundary-safe") {
                        options.wordMatch.boundarySafe = value == "1";
                        continue;
                    }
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
            if (key == "-model-output" && options.step == Step::Stats) {
                options.statsOutput = value;
                continue;
            }
        }
        error = "Invalid " + std::string(name) + " option: " + std::string(argument);
        return nullptr;
    }
    // Logical dump order must be captured before any state-removing rewrite.
    // Keep explicit conflicts visible, and allow -bitplanes=1 on its own.
    if (options.state.bitplanes) {
        for (const auto& [key, member] : stateFlags) {
            if (member == &StateOptions::bitplanes || member == &StateOptions::groups) continue;
            if (seen.contains(key) && options.state.*member) {
                error = "Cannot combine -bitplanes=1 with " + std::string(key) + "=1";
                return nullptr;
            }
            options.state.*member = false;
        }
    }
    if (options.allGraphs && !options.top.empty()) {
        error = "Cannot combine -all-graphs with -top";
        return nullptr;
    }
    if ((options.simplifyLeaves || options.pruneLocal) && (!options.allGraphs || options.fourState)) {
        error = "-simplify-leaves and -prune-local require -all-graphs and two-state projection";
        return nullptr;
    }
    if (options.packedLogic && (!options.fourState || !options.variant.empty())) {
        error = "-packed-logic requires a single four-state model";
        return nullptr;
    }
    if (options.randomizeUninitialized && !options.fourState) {
        error = "-randomize-uninitialized requires -logic-domain=4state";
        return nullptr;
    }
    if (options.randomizeInitialX && (!options.fourState || options.randomizeUninitialized || !options.variant.empty())) {
        error = "-randomize-initial-x requires a single four-state model without eager initialization";
        return nullptr;
    }
    if (!options.variant.empty() && !options.fourState) {
        error = "-guarded-variant requires -logic-domain=4state";
        return nullptr;
    }
    return std::make_unique<SimplifyPass>(name, std::move(options));
}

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
    if (name == "grhsim-simplify-two-state")
        return makePassForStep(name, Step::Projection, arguments, error);
    const auto step = std::ranges::find_if(steps, [name](const auto& entry) { return entry.first == name; });
    if (step == std::end(steps)) {
        error = "Unknown stage-one pass: " + std::string(name);
        return nullptr;
    }
    return makePassForStep(name, step->second, arguments, error);
}

} // namespace wolvrix::lib::transform::simplify

namespace wolvrix::lib::transform::event_staged {

std::unique_ptr<core::Pass> makeSimplifyStatsPass(std::span<const std::string_view> arguments,
                                                 std::string& error)
{
    return simplify::makePassForStep(statsPassName, simplify::Step::Stats, arguments, error);
}

} // namespace wolvrix::lib::transform::event_staged
