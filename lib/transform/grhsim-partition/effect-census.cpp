#include "effect-census.hpp"

#include "transform/grhsim-simplify/simplify.hpp"

#include "slang/text/Json.h"

#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;

void field(slang::JsonWriter& writer, std::string_view name, std::size_t count)
{
    writer.writeProperty(name);
    writer.writeValue(static_cast<uint64_t>(count));
}

void save(const std::filesystem::path& path, const slang::JsonWriter& writer)
{
    std::ofstream output(path);
    output << writer.view() << '\n';
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write effect census to " + path.string());
}

EffectCensusSnapshot captureLocalOperands(const Graph& graph, const EventAnalysis& analysis,
                                          std::span<const uint32_t> owners)
{
    EffectCensusSnapshot snapshot;
    snapshot.rows.resize(owners.size());
    const auto values = graph.values();
    const auto maxValue = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
    snapshot.fullyLocalValues.resize(static_cast<std::size_t>(maxValue) + 1);
    for (const auto value : values) {
        const auto producer = graph.valueDef(value);
        if (producer && owners[producer.index] != kNoCensusNode)
            snapshot.fullyLocalValues[value.index] = true;
    }
    for (const auto operation : graph.operations()) {
        const auto owner = owners[operation.index];
        if (owner == kNoCensusNode)
            continue;
        const auto operands = graph.opOperands(operation);
        auto& row = snapshot.rows[operation.index];
        row.generation = operation.generation;
        row.first = static_cast<uint32_t>(snapshot.internalOperands.size());
        for (std::size_t i = 0; i < operands.size(); ++i) {
            const auto value = operands[i];
            const auto producer = graph.valueDef(value);
            if (!producer || !analysis.isComputeUse(operation, i))
                continue;
            if (owners[producer.index] == owner)
                snapshot.internalOperands.push_back(value);
            else
                snapshot.fullyLocalValues[value.index] = false;
        }
        if (snapshot.internalOperands.size() > UINT32_MAX)
            throw std::invalid_argument("Too many effect census operand slots");
        row.last = static_cast<uint32_t>(snapshot.internalOperands.size());
    }
    return snapshot;
}

bool isLocalOperand(const EffectCensusSnapshot& snapshot, OperationId user, ValueId value)
{
    if (user.index >= snapshot.rows.size())
        return false;
    const auto& row = snapshot.rows[user.index];
    if (row.generation != user.generation)
        return false;
    const auto operands = std::span(snapshot.internalOperands).subspan(row.first, row.last - row.first);
    return std::ranges::find(operands, value) != operands.end();
}

} // namespace

EffectCensusSnapshot writeEffectCensus(const std::filesystem::path& path, const core::Graph& graph,
                                       const Cones& cones, const Schedule& schedule, bool captureForBaseline)
{
    const auto identities = collectDetectorIdentities(graph);
    const auto analysis = analyzeEvents(graph, cones, &identities);
    slang::JsonWriter writer;
    writer.setPrettyPrint(true);
    writer.startObject();
    field(writer, "schema_version", 1);
    writer.writeProperty("top");
    writer.writeValue(graph.symbol());
    auto aggregation = collectEffectAggregation(graph, cones, analysis, &writer, {}, false,
                                                schedule.simThreads, schedule.threadsDpi);
    const auto semanticOwners = collectSemanticOwnersForCensus(graph, cones);
    const auto owners = writeEffectDag(writer, graph, cones, analysis, aggregation, semanticOwners);
    writer.endObject();
    save(path, writer);
    return captureForBaseline ? captureLocalOperands(graph, analysis, owners) : EffectCensusSnapshot{};
}

std::filesystem::path writeEffectCensusBaseline(const std::filesystem::path& path, const core::Graph& graph,
                                                const Schedule& schedule, const EffectCensusSnapshot& snapshot)
{
    std::vector<NodeId> owners;
    const auto operations = graph.operations();
    if (!operations.empty()) {
        const auto maxOp = std::ranges::max(operations, {}, &OperationId::index).index;
        owners.resize(static_cast<std::size_t>(maxOp) + 1, noNode);
    }
    for (NodeId node = 0; node < schedule.nodes.size(); ++node)
        for (const auto operation : schedule.nodes[node].members)
            owners[operation.index] = node;

    std::size_t ordinary = 0, combToWrite = 0, pairs = 0, localPairs = 0;
    std::size_t anyLocal = 0, allWriteLocal = 0, localCompute = 0, fullyLocal = 0, originalProducers = 0;
    const auto externalPorts = simplify::externalPortValues(graph);
    std::vector<NodeId> targets;
    for (const auto& boundary : schedule.boundaries) {
        if (boundary.producer == noNode || boundary.consumers.empty())
            continue;
        ++ordinary;
        if (schedule.nodes[boundary.producer].kind != NodeKind::Combinational)
            continue;
        const auto value = boundary.value;
        targets.clear();
        for (const auto consumer : boundary.consumers)
            if (schedule.nodes[consumer].kind == NodeKind::Write)
                targets.push_back(consumer);
        if (targets.empty())
            continue;
        ++combToWrite;
        pairs += targets.size();
        const auto producer = graph.valueDef(value);
        if (producer.index < snapshot.rows.size() && snapshot.rows[producer.index].generation == producer.generation)
            ++originalProducers;
        const auto uses = graph.valueUsers(value);
        std::size_t local = 0;
        for (const auto target : targets) {
            bool found = false;
            bool allLocal = true;
            for (const auto& use : uses) {
                if (owners[use.operation.index] != target ||
                    (use.operandIndex >= 2 && isDelayedDisplay(graph, use.operation)))
                    continue;
                found = true;
                if (!isLocalOperand(snapshot, use.operation, value)) {
                    allLocal = false;
                    break;
                }
            }
            local += found && allLocal;
        }
        localPairs += local;
        anyLocal += local != 0;
        allWriteLocal += local == targets.size();
        const bool computeLocal = local && snapshot.fullyLocalValues[value.index];
        localCompute += computeLocal;
        fullyLocal += computeLocal && !boundary.event && !boundary.output && !boundary.nba &&
                      !externalPorts.contains(value);
    }

    const auto stats = collectStats(graph, schedule);
    slang::JsonWriter writer;
    writer.setPrettyPrint(true);
    writer.startObject();
    field(writer, "write_nodes", stats.writes);
    field(writer, "call_nodes", stats.calls);
    field(writer, "ordinary_xv", ordinary);
    field(writer, "comb_to_write_values", combToWrite);
    field(writer, "comb_to_write_values_with_original_producer", originalProducers);
    field(writer, "comb_to_write_pairs", pairs);
    field(writer, "internalized_write_pairs", localPairs);
    field(writer, "values_with_any_write_pair_internalized", anyLocal);
    field(writer, "values_with_all_write_pairs_internalized", allWriteLocal);
    field(writer, "ordinary_xv_eliminated", localCompute);
    field(writer, "fully_internalized_values", fullyLocal);
    writer.endObject();
    auto output = path;
    output.replace_extension(".baseline.json");
    save(output, writer);
    return output;
}

} // namespace wolvrix::lib::transform::partition
