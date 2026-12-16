#include "event-census-diagnostics.hpp"
#include "effect-census.hpp"

#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/events.hpp"

#include "slang/text/Json.h"

#include <algorithm>
#include <array>
#include <map>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

void field(slang::JsonWriter& writer, std::string_view name, std::string_view value)
{
    writer.writeProperty(name);
    writer.writeValue(value);
}

void field(slang::JsonWriter& writer, std::string_view name, std::size_t value)
{
    writer.writeProperty(name);
    writer.writeValue(static_cast<uint64_t>(value));
}

void writeProvenance(slang::JsonWriter& writer, const detail::FirrtlProvenance& provenance)
{
    writer.writeProperty("firrtl_provenance");
    writer.startArray();
    for (const auto& source : provenance.sources) {
        writer.startObject();
        field(writer, "file", source.file);
        field(writer, "line", source.line);
        field(writer, "module", source.module);
        field(writer, "instance", source.instance);
        field(writer, "scala", source.scala);
        writer.endObject();
    }
    writer.endArray();
    if (provenance.truncated)
        field(writer, "firrtl_provenance_truncated", provenance.truncated);
    if (provenance.synthetic) {
        writer.writeProperty("firrtl_provenance_synthetic");
        writer.writeValue(true);
    }
}

void writeOperation(slang::JsonWriter& writer, const Graph& graph, OperationId operation)
{
    field(writer, "operation_index", operation.index);
    field(writer, "operation", graph.operationDisplayName(operation));
    field(writer, "kind", toString(graph.opKind(operation)));
    const auto results = graph.opResults(operation);
    if (!results.empty())
        field(writer, "first_result", graph.valueDisplayName(results.front()));
    if (const auto declaration = stateDeclaration(graph, operation))
        field(writer, "state", graph.operationDisplayName(declaration));
    if (const auto location = graph.opSrcLoc(operation)) {
        if (!location->file.empty()) {
            field(writer, "location_file", location->file);
            field(writer, "location_line", location->line);
        }
        if (!location->pass.empty())
            field(writer, "location_pass", location->pass);
        if (!location->note.empty())
            field(writer, "location_note", location->note);
    }
    writeProvenance(writer, detail::firrtlProvenance(graph, operation));
}

enum class EmptyClass : uint8_t { None, NoUsers, OutputOnly, EmptyChain, Other };
constexpr std::array<std::string_view, 5> emptyNames{
    "", "no_users", "output_only", "empty_chain", "other",
};
enum Anchor : uint8_t { DeclaredOp = 1, DeclaredValue = 2, Port = 4, ExternalPort = 8, Effect = 16 };

struct EmptyOperation {
    EmptyClass category = EmptyClass::None;
    uint8_t terminalAnchors = 0;
    uint8_t downstreamAnchors = 0;
    OperationId next;
};

struct EmptySummary {
    std::size_t operations = 0;
    std::map<OperationKind, std::size_t> kinds;
    std::map<uint8_t, std::size_t> anchors, terminalAnchors, downstreamAnchors;
    std::array<OperationId, 2> examples{};
    std::array<bool, 2> exampleSourced{};
};

void writeAnchorCounts(slang::JsonWriter& writer, std::string_view key,
                       const std::map<uint8_t, std::size_t>& counts)
{
    constexpr std::array<std::pair<Anchor, std::string_view>, 5> anchors{{
        {DeclaredOp, "declared_operation"}, {DeclaredValue, "declared_value"},
        {Port, "graph_port"}, {ExternalPort, "external_instance_port"}, {Effect, "non_pure_effect"},
    }};
    writer.writeProperty(key);
    writer.startArray();
    for (const auto& [mask, operations] : counts) {
        writer.startObject();
        field(writer, "operations", operations);
        writer.writeProperty("roots");
        writer.startArray();
        for (const auto& [bit, name] : anchors)
            if (mask & bit)
                writer.writeValue(name);
        writer.endArray();
        writer.endObject();
    }
    writer.endArray();
}

void writeEmpty(slang::JsonWriter& writer, const Graph& graph, const Cones& cones,
                const EventAnalysis& analysis, const EventCensus& census)
{
    std::array<EmptySummary, emptyNames.size()> summaries;
    const auto topological = topologicalOperations(graph);
    const auto highest = topological.empty() ? 0 : std::ranges::max(topological, {}, &OperationId::index).index;
    std::vector<EmptyOperation> classification(static_cast<std::size_t>(highest) + 1);
    std::unordered_set<ValueId, ValueIdHash> outputPorts;
    for (const auto& output : graph.outputPorts())
        outputPorts.insert(output.value);
    for (const auto& inout : graph.inoutPorts()) {
        outputPorts.insert(inout.out);
        outputPorts.insert(inout.oe);
    }
    const auto externalPorts = simplify::externalPortValues(graph);
    std::map<std::string_view, std::size_t> otherUses;
    for (auto iter = topological.rbegin(); iter != topological.rend(); ++iter) {
        const auto operation = *iter;
        const auto* events = analysis.find(operation);
        if (!events || analysis.event(events->userEvent).kind != EventKind::Empty)
            continue;

        auto& entry = classification[operation.index];
        bool hasUsers = false;
        bool outputOnly = true;
        bool emptyChain = true;
        uint8_t anchors = 0;
        if (graph.isDeclaredSymbol(graph.operationSymbol(operation)))
            anchors |= DeclaredOp;
        const auto effect = operationEffect(graph, operation);
        if (effect != OpEffect::Pure && effect != OpEffect::ReadState)
            anchors |= Effect;
        std::string_view otherUse;
        for (const auto result : graph.opResults(operation)) {
            if (graph.isDeclaredSymbol(graph.valueSymbol(result)))
                anchors |= DeclaredValue;
            if (graph.valueIsInput(result) || graph.valueIsOutput(result) || graph.valueIsInout(result))
                anchors |= Port;
            if (externalPorts.contains(result))
                anchors |= ExternalPort;
            if (outputPorts.contains(result)) {
                hasUsers = true;
                emptyChain = false;
            }
            for (const auto& use : graph.valueUsers(result)) {
                hasUsers = true;
                const auto& user = classification[use.operation.index];
                const auto kind = user.category;
                const auto phase = cones.operations.at(use.operation);
                const bool outputUse = phase == Cone::Output ||
                    (use.operandIndex >= 2 && isDelayedDisplay(graph, use.operation));
                outputOnly &= outputUse;
                entry.downstreamAnchors |= user.downstreamAnchors;
                if (!outputUse && kind != EmptyClass::None && kind != EmptyClass::Other) {
                    if (!entry.next)
                        entry.next = use.operation;
                    entry.terminalAnchors |= user.terminalAnchors;
                } else {
                    emptyChain = false;
                    if (kind == EmptyClass::Other)
                        otherUse = "empty_consumer_with_other_uses";
                    else if (!outputUse)
                        otherUse = toString(graph.opKind(use.operation));
                    else if (otherUse.empty())
                        otherUse = "mixed_output_and_empty_users";
                }
            }
        }
        if (!hasUsers)
            entry.category = EmptyClass::NoUsers;
        else if (outputOnly)
            entry.category = EmptyClass::OutputOnly;
        else if (emptyChain)
            entry.category = EmptyClass::EmptyChain;
        else {
            entry.category = EmptyClass::Other;
            ++otherUses[otherUse.empty() ? "mixed_port_and_operation_users" : otherUse];
        }
        if (entry.category != EmptyClass::EmptyChain)
            entry.terminalAnchors = anchors;
        entry.downstreamAnchors |= anchors;

        auto& summary = summaries[static_cast<std::size_t>(entry.category)];
        ++summary.operations;
        ++summary.kinds[graph.opKind(operation)];
        ++summary.anchors[anchors];
        ++summary.terminalAnchors[entry.terminalAnchors];
        ++summary.downstreamAnchors[entry.downstreamAnchors];
        const auto example = static_cast<std::size_t>(entry.downstreamAnchors != 0);
        if (!summary.exampleSourced[example]) {
            const auto provenance = detail::firrtlProvenance(graph, operation);
            if (!summary.examples[example] || !provenance.sources.empty())
                summary.examples[example] = operation;
            summary.exampleSourced[example] = !provenance.sources.empty();
        }
    }

    std::size_t total = 0;
    for (const auto& summary : summaries)
        total += summary.operations;
    if (total != census.userEvents.front())
        throw std::logic_error("Empty-event diagnostic count differs from census");

    writer.writeProperty("empty_user_diagnostics");
    writer.startObject();
    for (std::size_t i = 1; i < summaries.size(); ++i) {
        const auto& summary = summaries[i];
        writer.writeProperty(emptyNames[i]);
        writer.startObject();
        field(writer, "operations", summary.operations);
        writeAnchorCounts(writer, "direct_simplify_dce_root_masks", summary.anchors);
        writeAnchorCounts(writer, "terminal_simplify_dce_root_masks", summary.terminalAnchors);
        writeAnchorCounts(writer, "direct_or_downstream_simplify_dce_root_masks", summary.downstreamAnchors);
        std::vector<std::pair<OperationKind, std::size_t>> kinds(summary.kinds.begin(), summary.kinds.end());
        std::ranges::sort(kinds, [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : toString(a.first) < toString(b.first);
        });
        writer.writeProperty("top_5_kinds");
        writer.startArray();
        for (const auto& [kind, count] : std::span(kinds).first(std::min<std::size_t>(5, kinds.size()))) {
            writer.startObject();
            field(writer, "kind", toString(kind));
            field(writer, "operations", count);
            writer.endObject();
        }
        writer.endArray();
        writer.writeProperty("examples");
        writer.startArray();
        for (const auto operation : summary.examples) {
            if (!operation)
                continue;
            writer.startObject();
            writeOperation(writer, graph, operation);
            writer.writeProperty("has_simplify_dce_root_at_or_after_operation");
            writer.writeValue(classification[operation.index].downstreamAnchors != 0);
            if (i == static_cast<std::size_t>(EmptyClass::EmptyChain)) {
                auto terminal = operation;
                std::size_t distance = 0;
                while (const auto user = classification[terminal.index].next) {
                    terminal = user;
                    ++distance;
                }
                writer.writeProperty("terminal_example");
                writer.startObject();
                field(writer, "ssa_edges", distance);
                field(writer, "category", emptyNames[static_cast<std::size_t>(classification[terminal.index].category)]);
                writeOperation(writer, graph, terminal);
                writer.endObject();
            }
            writer.endObject();
        }
        writer.endArray();
        writer.endObject();
    }
    writer.writeProperty("other_user_witnesses_by_kind");
    writer.startObject();
    for (const auto& [kind, count] : otherUses)
        field(writer, kind, count);
    writer.endObject();
    writer.endObject();
}

enum class GateClass { PrimaryClock, AsyncReset, GatedClock, DerivedClock, Other };
constexpr std::array<std::string_view, 5> gateNames{
    "primary_clock", "clock_and_async_reset", "latch_gated_clock", "register_derived_clock", "other",
};

struct GateEvidence {
    OperationId member;
    OperationId asyncWriter;
    ValueId reset;
    bool conflictingReset = false;
};

ValueId valueThroughAssign(const Graph& graph, ValueId value)
{
    while (const auto definition = graph.valueDef(value)) {
        if (graph.opKind(definition) != grh::op::assign)
            break;
        const auto operands = graph.opOperands(definition);
        if (operands.size() != 1 || !graph.sameValueType(value, operands.front()))
            break;
        value = operands.front();
    }
    return value;
}

OperationId definitionThroughAssign(const Graph& graph, ValueId value)
{
    return graph.valueDef(valueThroughAssign(graph, value));
}

OperationId projectedRegister(const Graph& graph, ValueId root)
{
    auto producer = definitionThroughAssign(graph, root);
    while (producer && graph.opKind(producer) == grh::op::sliceStatic)
        producer = definitionThroughAssign(graph, graph.opOperands(producer).front());
    if (producer) {
        const auto kind = graph.opKind(producer);
        if (kind == grh::op::registerReadPort || kind == grh::op::registerReadArrayPort)
            return producer;
    }
    return {};
}

bool isResetSyncRegister(const Graph& graph, OperationId read)
{
    const auto state = stateDeclaration(graph, read);
    if (!state)
        return false;
    const auto name = graph.operationDisplayName(state);
    if (name.ends_with("$pipe_reset") || name == "pipe_reset") {
        const auto provenance = detail::firrtlProvenance(graph, state);
        return std::ranges::any_of(provenance.sources, [](const auto& source) {
            return source.module == "ResetGen" || source.module.starts_with("ResetGen_") ||
                   source.scala.find("ResetGen.scala") != std::string::npos;
        });
    }
    return name.find("AsyncResetSynchronizer") != std::string::npos;
}

bool feedsFromResetSync(const Graph& graph, ValueId value)
{
    std::vector<ValueId> pending{value};
    std::unordered_set<ValueId, ValueIdHash> visited;
    while (!pending.empty()) {
        const auto root = pending.back();
        pending.pop_back();
        if (!visited.insert(root).second)
            continue;
        if (const auto read = projectedRegister(graph, root); read && isResetSyncRegister(graph, read))
            return true;
        const auto def = definitionThroughAssign(graph, root);
        if (!def)
            continue;
        const auto kind = graph.opKind(def);
        const auto args = graph.opOperands(def);
        if (kind == grh::op::mux) {
            pending.insert(pending.end(), args.begin() + 1, args.end());
        } else if (kind == grh::op::bitAnd || kind == grh::op::logicAnd ||
                   kind == grh::op::bitOr || kind == grh::op::logicOr || kind == grh::op::bitNot ||
                   kind == grh::op::logicNot || kind == grh::op::sliceStatic) {
            pending.insert(pending.end(), args.begin(), args.end());
        }
    }
    return false;
}

OperationId clockGateLatch(const Graph& graph, ValueId root)
{
    const auto def = definitionThroughAssign(graph, root);
    if (!def)
        return {};
    const auto kind = graph.opKind(def);
    if (kind == grh::op::latchReadPort)
        return def;
    if (kind == grh::op::bitAnd || kind == grh::op::logicAnd) {
        for (const auto operand : graph.opOperands(def)) {
            auto input = definitionThroughAssign(graph, operand);
            // S-09 expands a transparent latch read to mux(enable, data, held).
            // Its held arm still uses the latch state.
            while (input && graph.opKind(input) == grh::op::mux)
                input = definitionThroughAssign(graph, graph.opOperands(input)[2]);
            if (input && graph.opKind(input) == grh::op::latchReadPort)
                return input;
        }
    }
    return {};
}

bool isInlineClockGate(const Graph& graph, ValueId root)
{
    const auto definition = graph.valueDef(root);
    if (!definition || graph.opKind(definition) != grh::op::bitAnd)
        return false;
    const auto location = graph.opSrcLoc(definition);
    return location && location->file.starts_with("generated-sv:") &&
           location->file.ends_with("/inline/ClockGate.sv");
}

std::vector<GateEvidence> collectGateEvidence(const Graph& graph, const EventAnalysis& analysis,
                                             const DetectorIdentities& identities)
{
    std::vector<GateEvidence> evidence(analysis.eventCount());
    for (const auto operation : graph.operations()) {
        const auto* events = analysis.find(operation);
        if (!events || analysis.event(events->userEvent).kind != EventKind::Gate)
            continue;
        auto& exemplar = evidence[events->userEvent].member;
        if (!exemplar || (events->selfEvent == events->userEvent &&
                          analysis.find(exemplar)->selfEvent != events->userEvent))
            exemplar = operation;
        const auto kind = graph.opKind(operation);
        if (!isWrite(kind) || analysis.event(events->selfEvent).detectors.size() != 2 ||
            readAttribute<std::string>(graph, operation, "firrtl.resetWriter") != "async")
            continue;

        auto& entry = evidence[events->selfEvent];
        if (!entry.asyncWriter)
            entry.asyncWriter = operation;
        // Import sorts the raw events before constructing fire. FIRRTL lowering
        // uses the actual reset expression as the marked reset writer's enable.
        const auto enable = valueThroughAssign(graph, graph.opOperands(operation)[1]);
        const auto detectors = eventGate(graph, operation);
        ValueId reset;
        for (const auto detector : detectors) {
            const auto& identity = *identities.find(detector);
            if (identity.root != enable && valueThroughAssign(graph, identity.source) != enable)
                continue;
            if (reset && reset != identity.root)
                entry.conflictingReset = true;
            reset = identity.root;
        }
        if (!reset)
            continue;
        if (entry.reset && entry.reset != reset)
            entry.conflictingReset = true;
        if (!entry.reset) {
            entry.asyncWriter = operation;
            entry.reset = reset;
        }
    }
    return evidence;
}

void writeGateExample(slang::JsonWriter& writer, const Graph& graph, const DetectorIdentities& identities,
                      const Event& event, const GateEvidence& evidence, std::size_t operations)
{
    writer.startObject();
    field(writer, "operations", operations);
    writer.writeProperty("member");
    writer.startObject();
    writeOperation(writer, graph, evidence.asyncWriter ? evidence.asyncWriter : evidence.member);
    writer.endObject();
    writer.writeProperty("detectors");
    writer.startArray();
    for (const auto detector : event.detectors) {
        const auto& identity = *identities.find(detector);
        const auto root = identity.root;
        const auto def = graph.valueDef(root);
        writer.startObject();
        field(writer, "edge", readAttribute<std::string>(graph, detector, "edge").value());
        field(writer, "raw_signal", graph.valueDisplayName(identity.source));
        field(writer, "root", graph.valueDisplayName(root));
        field(writer, "root_kind", detectorRootKindName(detectorRootKind(graph, root)));
        if (root == evidence.reset && !evidence.conflictingReset)
            field(writer, "role", "async_reset");
        if (def) {
            writer.writeProperty("root_operation");
            writer.startObject();
            writeOperation(writer, graph, def);
            writer.endObject();
        }
        if (const auto latch = clockGateLatch(graph, root); latch && latch != def) {
            writer.writeProperty("gate_latch");
            writer.startObject();
            writeOperation(writer, graph, latch);
            writer.endObject();
        } else if (isInlineClockGate(graph, root)) {
            field(writer, "gate_evidence", "inline_ClockGate.sv");
        }
        if (const auto reg = projectedRegister(graph, root); reg && reg != def) {
            writer.writeProperty("source_register");
            writer.startObject();
            writeOperation(writer, graph, reg);
            writer.endObject();
        }
        writeProvenance(writer, detail::firrtlProvenance(graph, detector));
        writer.endObject();
    }
    writer.endArray();
    writer.endObject();
}

void writeGateSources(slang::JsonWriter& writer, const Graph& graph, const EventAnalysis& analysis,
                      const EventCensus& census, const DetectorIdentities& identities)
{
    struct Summary {
        std::size_t operations = 0;
        std::vector<std::pair<EventId, std::size_t>> gates;
    };
    struct ResetSummary {
        std::size_t operations = 0;
        std::size_t gates = 0;
        OperationId writer;
    };
    const auto evidence = collectGateEvidence(graph, analysis, identities);
    std::array<Summary, gateNames.size()> summaries;
    std::unordered_map<ValueId, ResetSummary, ValueIdHash> resets;
    std::size_t unresolvedResetOperations = 0;
    std::size_t unresolvedResetGates = 0;
    std::size_t asyncOnGatedClockOperations = 0;
    std::size_t asyncOnGatedClockGates = 0;
    const auto inputs = graph.inputPorts();
    const auto clock = std::ranges::find(inputs, "clock", &Port::name);
    const auto primary = clock == inputs.end() ? ValueId{} : clock->value;
    for (EventId id = 0; id < census.userEvents.size(); ++id) {
        const auto& event = analysis.event(id);
        const auto count = census.userEvents[id];
        if (event.kind != EventKind::Gate || !count)
            continue;

        const auto& proof = evidence[id];
        bool gated = false;
        bool derived = false;
        for (const auto detector : event.detectors) {
            const auto root = identities.find(detector)->root;
            if (root == proof.reset && !proof.conflictingReset)
                continue;
            gated |= clockGateLatch(graph, root) || isInlineClockGate(graph, root);
            if (const auto reg = projectedRegister(graph, root))
                derived |= !isResetSyncRegister(graph, reg);
        }
        GateClass category = GateClass::Other;
        if (event.detectors.size() == 1 && identities.find(event.detectors.front())->root == primary &&
            readAttribute<std::string>(graph, event.detectors.front(), "edge") == "posedge") {
            category = GateClass::PrimaryClock;
        } else if (proof.asyncWriter) {
            category = GateClass::AsyncReset;
            if (gated) {
                asyncOnGatedClockOperations += count;
                ++asyncOnGatedClockGates;
            }
            if (proof.reset && !proof.conflictingReset) {
                auto& reset = resets[proof.reset];
                reset.operations += count;
                ++reset.gates;
                if (!reset.writer)
                    reset.writer = proof.asyncWriter;
            } else {
                unresolvedResetOperations += count;
                ++unresolvedResetGates;
            }
        } else if (gated) {
            category = GateClass::GatedClock;
        } else if (derived) {
            category = GateClass::DerivedClock;
        }
        auto& summary = summaries[static_cast<std::size_t>(category)];
        summary.operations += count;
        summary.gates.emplace_back(id, count);
    }

    writer.writeProperty("canonical_gate_sources");
    writer.startObject();
    for (std::size_t i = 0; i < summaries.size(); ++i) {
        auto& summary = summaries[i];
        writer.writeProperty(gateNames[i]);
        writer.startObject();
        field(writer, "operations", summary.operations);
        field(writer, "distinct_gates", summary.gates.size());
        std::ranges::sort(summary.gates, [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        writer.writeProperty("examples");
        writer.startArray();
        for (const auto& [id, count] : std::span(summary.gates).first(std::min<std::size_t>(5, summary.gates.size())))
            writeGateExample(writer, graph, identities, analysis.event(id), evidence[id], count);
        writer.endArray();
        writer.endObject();
    }
    field(writer, "unresolved_async_reset_operations", unresolvedResetOperations);
    field(writer, "unresolved_async_reset_gates", unresolvedResetGates);
    field(writer, "async_reset_with_gated_clock_operations", asyncOnGatedClockOperations);
    field(writer, "async_reset_with_gated_clock_gates", asyncOnGatedClockGates);
    writer.writeProperty("async_reset_roots");
    writer.startArray();
    std::vector<std::pair<ValueId, ResetSummary>> sortedResets(resets.begin(), resets.end());
    std::ranges::sort(sortedResets, [](const auto& a, const auto& b) {
        return a.second.operations != b.second.operations ? a.second.operations > b.second.operations :
                                                            a.first.index < b.first.index;
    });
    for (const auto& [root, reset] : sortedResets) {
        writer.startObject();
        field(writer, "root", graph.valueDisplayName(root));
        field(writer, "kind", detectorRootKindName(detectorRootKind(graph, root)));
        field(writer, "operations", reset.operations);
        field(writer, "distinct_gates", reset.gates);
        const auto reg = projectedRegister(graph, root);
        if (reg && isResetSyncRegister(graph, reg)) {
            field(writer, "origin", "reset_synchronizer_register_or_projection");
        } else if (feedsFromResetSync(graph, root)) {
            field(writer, "origin", "logic_fed_by_reset_synchronizer");
        } else {
            field(writer, "origin", "other_reset_source");
        }
        writeProvenance(writer, detail::firrtlValueProvenance(graph, root));
        writer.writeProperty("async_writer");
        writer.startObject();
        writeOperation(writer, graph, reset.writer);
        writer.endObject();
        writer.endObject();
    }
    writer.endArray();
    writer.endObject();
}

} // namespace

void writeCensusOperation(slang::JsonWriter& writer, const core::Graph& graph,
                          core::OperationId operation)
{
    writer.startObject();
    writeOperation(writer, graph, operation);
    writer.endObject();
}

void writeEventCensusDiagnostics(slang::JsonWriter& writer, const core::Graph& graph,
                                 const Cones& cones, const EventAnalysis& analysis,
                                 const EventCensus& census, const DetectorIdentities& identities)
{
    writeEmpty(writer, graph, cones, analysis, census);
    writeGateSources(writer, graph, analysis, census, identities);
}

} // namespace wolvrix::lib::transform::partition
