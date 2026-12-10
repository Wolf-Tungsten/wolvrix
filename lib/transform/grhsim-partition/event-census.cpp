#include "event-census.hpp"

#include "event-census-diagnostics.hpp"

#include "core/attributes.hpp"
#include "transform/grhsim-partition/events.hpp"

#include "slang/numeric/SVInt.h"
#include "slang/text/Json.h"

#include <algorithm>
#include <array>
#include <bit>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace std::string_view_literals;

void field(slang::JsonWriter& writer, std::string_view name, std::size_t value)
{
    writer.writeProperty(name);
    writer.writeValue(static_cast<uint64_t>(value));
}

void field(slang::JsonWriter& writer, std::string_view name, std::string_view value)
{
    writer.writeProperty(name);
    writer.writeValue(value);
}

void writeDetectorRoot(slang::JsonWriter& writer, const core::Graph& graph, core::ValueId root)
{
    field(writer, "root_index", root.index);
    field(writer, "root_kind", detectorRootKindName(detectorRootKind(graph, root)));
    if (const auto producer = graph.valueDef(root)) {
        field(writer, "root_operation_kind", core::toString(graph.opKind(producer)));
        if (const auto state = stateDeclaration(graph, producer))
            field(writer, "root_state", graph.operationDisplayName(state));
    }
}

void writeEvent(slang::JsonWriter& writer, const core::Graph& graph, const EventAnalysis& analysis,
                EventId event, const DetectorIdentities* detectorIdentities)
{
    writer.startObject();
    const auto& descriptor = analysis.event(event);
    if (descriptor.kind == EventKind::Empty) {
        field(writer, "kind", "empty"sv);
    } else if (descriptor.kind == EventKind::Top) {
        field(writer, "kind", "top"sv);
    } else {
        field(writer, "kind", "gate"sv);
        writer.writeProperty("detectors");
        writer.startArray();
        for (const auto detector : descriptor.detectors) {
            const auto edge = core::readAttribute<std::string>(graph, detector, "edge").value();
            const auto source = graph.opOperands(detector).front();
            writer.startObject();
            field(writer, "operation_index", detector.index);
            field(writer, "detector", graph.operationDisplayName(detector));
            field(writer, "edge", edge);
            if (detectorIdentities) {
                const auto& identity = *detectorIdentities->find(detector);
                field(writer, "signal", graph.valueDisplayName(identity.root));
                field(writer, "sample_signal", graph.valueDisplayName(source));
                writeDetectorRoot(writer, graph, identity.root);
            } else {
                field(writer, "signal", graph.valueDisplayName(source));
            }
            writer.endObject();
        }
        writer.endArray();
    }
    writer.endObject();
}

template <typename Entry>
std::vector<std::pair<Entry, std::size_t>> mostFrequent(const std::map<Entry, std::size_t>& counts,
                                                       std::size_t limit)
{
    std::vector<std::pair<Entry, std::size_t>> ranked(counts.begin(), counts.end());
    std::ranges::sort(ranked, [](const auto& left, const auto& right) {
        if (left.second != right.second)
            return left.second > right.second;
        return left.first < right.first;
    });
    if (ranked.size() > limit)
        ranked.resize(limit);
    return ranked;
}

struct RepeatedSamples {
    std::size_t groups = 0;
    std::size_t detectors = 0;

    void add(std::size_t count)
    {
        if (count > 1) {
            ++groups;
            detectors += count;
        }
    }
};

void writeRepeatedSamples(slang::JsonWriter& writer, std::string_view name, const RepeatedSamples& samples)
{
    writer.writeProperty(name);
    writer.startObject();
    field(writer, "groups", samples.groups);
    field(writer, "detectors", samples.detectors);
    field(writer, "excess_detectors", samples.detectors - samples.groups);
    writer.endObject();
}

bool sameDetectorHistory(const core::Graph& graph, core::OperationId first, core::OperationId second)
{
    const auto attribute = [&](core::OperationId detector, std::string_view key) {
        return core::readAttribute<std::string>(graph, detector, key).value();
    };
    if (attribute(first, "sampleScope") != attribute(second, "sampleScope") ||
        attribute(first, "historyUpdate") != attribute(second, "historyUpdate"))
        return false;
    const auto firstInit = attribute(first, "prevInit");
    const auto secondInit = attribute(second, "prevInit");
    return firstInit == secondInit || exactlyEqual(slang::SVInt::fromString(firstInit),
                                                   slang::SVInt::fromString(secondInit));
}

void writeDetectorIdentities(slang::JsonWriter& writer, const core::Graph& graph,
                             const DetectorIdentities& identities)
{
    struct RootGroup {
        core::ValueId value;
        std::map<uint32_t, std::size_t> samples;
        std::map<std::pair<uint32_t, std::string>, std::size_t> edgeSamples;
    };
    std::map<uint32_t, RootGroup> roots;
    std::map<uint32_t, std::size_t> rootCounts;
    std::size_t canonicalCount = 0;
    std::size_t historyMismatches = 0;
    std::unordered_set<core::OperationId, core::OperationIdHash> differingHistories;
    for (const auto& [detector, identity] : identities.entries()) {
        const auto edge = core::readAttribute<std::string>(graph, detector, "edge").value();
        auto& root = roots[identity.root.index];
        root.value = identity.root;
        ++rootCounts[identity.root.index];
        ++root.samples[identity.source.index];
        ++root.edgeSamples[{identity.source.index, edge}];
        if (identity.representative == detector) {
            ++canonicalCount;
        } else if (!sameDetectorHistory(graph, detector, identity.representative)) {
            ++historyMismatches;
            differingHistories.insert(identity.representative);
        }
    }
    RepeatedSamples bySample;
    RepeatedSamples byEdgeSample;
    for (const auto& [index, root] : roots) {
        for (const auto& [sample, count] : root.samples)
            bySample.add(count);
        for (const auto& [sample, count] : root.edgeSamples)
            byEdgeSample.add(count);
    }

    writer.writeProperty("detector_identities");
    writer.startObject();
    field(writer, "detectors", identities.entries().size());
    field(writer, "distinct_edge_roots", canonicalCount);
    field(writer, "distinct_roots", roots.size());
    writeRepeatedSamples(writer, "repeated_sample_ssa", bySample);
    writeRepeatedSamples(writer, "repeated_edge_and_sample_ssa", byEdgeSample);
    field(writer, "groups_with_history_mismatch", differingHistories.size());
    field(writer, "detectors_with_history_differing_from_representative", historyMismatches);
    writer.writeProperty("copy_hops");
    writer.startArray();
    for (const auto& [kind, hops] : identities.copyHops()) {
        writer.startObject();
        field(writer, "kind", core::toString(kind));
        field(writer, "hops", hops);
        writer.endObject();
    }
    writer.endArray();
    writer.writeProperty("top_20_roots");
    writer.startArray();
    for (const auto& [index, count] : mostFrequent(rootCounts, 20)) {
        const auto& root = roots.at(index);
        writer.startObject();
        field(writer, "root", graph.valueDisplayName(root.value));
        field(writer, "detectors", count);
        field(writer, "distinct_sample_ssa", root.samples.size());
        field(writer, "distinct_edge_and_sample_ssa", root.edgeSamples.size());
        writeDetectorRoot(writer, graph, root.value);
        writer.endObject();
    }
    writer.endArray();
    writer.endObject();
}

void writeReasons(slang::JsonWriter& writer, std::string_view key,
                  const EventCensus& census, bool multiple)
{
    writer.writeProperty(key);
    writer.startArray();
    for (std::size_t reasons = 1; reasons < census.topReasonCombinations.size(); ++reasons) {
        const auto count = census.topReasonCombinations[reasons];
        if (count == 0 || (std::popcount(reasons) > 1) != multiple)
            continue;
        writer.startObject();
        field(writer, "operations", count);
        writer.writeProperty("reasons");
        writer.startArray();
        for (const auto reason : topReasonKinds)
            if (reasons & static_cast<TopReasons>(reason))
                writer.writeValue(topReasonName(reason));
        writer.endArray();
        writer.endObject();
    }
    writer.endArray();
}
} // namespace

void writeEventCensus(const std::filesystem::path& path, const core::Graph& graph, const Cones& cones,
                      bool canonicalRoots)
{
    const auto detectorIdentities = canonicalRoots ? std::optional(collectDetectorIdentities(graph)) : std::nullopt;
    const auto* identities = detectorIdentities ? &*detectorIdentities : nullptr;
    const auto analysis = analyzeEvents(graph, cones, identities);
    const auto census = collectEventCensus(graph, cones, analysis);
    std::array<std::size_t, 2> terminalEvents{};
    std::map<EventId, std::size_t> userGates;
    for (EventId event = 0; event < census.userEvents.size(); ++event) {
        const auto count = census.userEvents[event];
        switch (analysis.event(event).kind) {
            case EventKind::Empty: terminalEvents[0] = count; break;
            case EventKind::Top: terminalEvents[1] = count; break;
            case EventKind::Gate:
                if (count)
                    userGates.emplace(event, count);
                break;
        }
    }
    slang::JsonWriter writer;
    writer.setPrettyPrint(true);
    writer.startObject();
    field(writer, "schema", "wolvrix.grhsim.event-census.v1"sv);
    field(writer, "top", graph.symbol());
    field(writer, "compute_operations", census.computeOperations);
    writer.writeProperty("op_self_event");
    writer.startObject();
    field(writer, "empty", census.selfEvents[static_cast<std::size_t>(EventKind::Empty)]);
    field(writer, "gate", census.selfEvents[static_cast<std::size_t>(EventKind::Gate)]);
    field(writer, "top", census.selfEvents[static_cast<std::size_t>(EventKind::Top)]);
    writer.endObject();
    writer.writeProperty("op_user_event");
    writer.startObject();
    field(writer, "empty", terminalEvents[0]);
    field(writer, "top", terminalEvents[1]);
    field(writer, "distinct_gates", userGates.size());
    writer.writeProperty("top_20_gates");
    writer.startArray();
    for (const auto& [event, count] : mostFrequent(userGates, 20)) {
        writer.startObject();
        field(writer, "operations", count);
        writer.writeProperty("event");
        writeEvent(writer, graph, analysis, event, identities);
        writer.endObject();
    }
    writer.endArray();
    writer.endObject();
    writer.writeProperty("empty_self_top_user");
    writer.startObject();
    writeReasons(writer, "single_reason", census, false);
    writeReasons(writer, "multiple_reasons", census, true);
    field(writer, "output_only", census.outputOnly);
    field(writer, "output_only_become_gate", census.outputOnlyReturningToGate);
    field(writer, "become_gate_compute_users_only", census.returnsToGate);
    writer.endObject();
    writer.writeProperty("cross_event_ssa_edges");
    writer.startObject();
    std::size_t totalCrossEvents = 0;
    for (const auto& [pair, count] : census.crossEventEdges)
        totalCrossEvents += count;
    field(writer, "total", totalCrossEvents);
    writer.writeProperty("top_10_pairs");
    writer.startArray();
    for (const auto& [pair, count] : mostFrequent(census.crossEventEdges, 10)) {
        writer.startObject();
        field(writer, "edges", count);
        writer.writeProperty("producer");
        writeEvent(writer, graph, analysis, pair.first, identities);
        writer.writeProperty("consumer");
        writeEvent(writer, graph, analysis, pair.second, identities);
        writer.endObject();
    }
    writer.endArray();
    writer.endObject();
    writer.writeProperty("invariant");
    writer.startObject();
    field(writer, "checked_edges", census.invariantCheckedEdges);
    field(writer, "violations", census.invariantViolations);
    writer.endObject();
    if (identities) {
        writeDetectorIdentities(writer, graph, *identities);
        writeEventCensusDiagnostics(writer, graph, cones, analysis, census, *identities);
    }
    writer.endObject();

    if (!path.parent_path().empty())
        std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path);
    output << writer.view() << '\n';
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write event census to " + path.string());
    if (census.invariantViolations != 0)
        throw std::runtime_error("Event census found " + std::to_string(census.invariantViolations) +
                                 " event subset violations");
}
} // namespace wolvrix::lib::transform::partition
