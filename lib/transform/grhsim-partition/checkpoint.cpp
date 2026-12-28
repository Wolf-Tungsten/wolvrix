#include "transform/grhsim-partition/partition.hpp"
#include "transform/grhsim-partition/events.hpp"

#include "core/detail/serialization_ids.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
using Rows = std::vector<int64_t>;
constexpr int64_t version = 2;
constexpr int64_t nodeRowMarker = -1;
constexpr int64_t topologyMarker = -17;
constexpr int64_t mtaskMetaMarker = -18;
constexpr int64_t threadsMarker = -2;
constexpr int64_t eventKindBase = static_cast<int64_t>(NodeKind::Call) + 1;
constexpr std::string_view epsilonKey = "grhsim.partition.epsilon";
constexpr std::string_view duplicateCountsKey = "grhsim.partition.duplicate-counts";
constexpr std::string_view decodeKey = "grhsim.partition.decode-families";
constexpr std::string_view activityDrivenOutputsKey = "grhsim.partition.activity-driven-outputs";
constexpr std::string_view unboundedWritesKey = "grhsim.partition.unbounded-writes";
constexpr std::string_view packKey = "grhsim.partition.pack";
constexpr std::string_view semanticKey = "grhsim.partition.semantic-owners";
constexpr std::string_view semanticOversizedKey = "grhsim.partition.semantic-oversized";
constexpr std::string_view nodeEventsKey = "grhsim.partition.sn-events";
constexpr std::string_view eventContractKey = "grhsim.partition.event-contract";

struct LocalIds {
    explicit LocalIds(const Graph& graph)
    {
        const auto operationsInGraph = graph.operations();
        const auto valuesInGraph = graph.values();
        if (!operationsInGraph.empty())
            operations.resize(static_cast<std::size_t>(
                std::ranges::max(operationsInGraph, {}, &OperationId::index).index) + 1);
        if (!valuesInGraph.empty())
            values.resize(static_cast<std::size_t>(
                std::ranges::max(valuesInGraph, {}, &ValueId::index).index) + 1);
        detail::forEachSerializedOperation(graph, [&](uint32_t local, OperationId operation) {
            operations[operation.index] = local;
        });
        detail::forEachSerializedValue(graph, [&](uint32_t local, ValueId value) {
            values[value.index] = local;
        });
    }

    std::vector<uint32_t> operations;
    std::vector<uint32_t> values;
};

template<typename Range, typename Encode>
void appendList(Rows& rows, const Range& range, Encode&& encode)
{
    rows.push_back(static_cast<int64_t>(range.size()));
    for (const auto item : range)
        rows.push_back(encode(item));
}

int64_t encodeNode(NodeId node)
{
    return node == noNode ? -1 : static_cast<int64_t>(node);
}

class Reader {
public:
    Reader(const Graph& graph, std::span<const int64_t> rows) : graph_(graph), rows_(rows) {}

    int64_t next()
    {
        if (rows_.empty())
            throw std::invalid_argument("Truncated stage-two schedule");
        const auto value = rows_.front();
        rows_ = rows_.subspan(1);
        return value;
    }

    std::size_t size()
    {
        const auto count = next();
        if (count < 0)
            throw std::invalid_argument("Negative stage-two count");
        return static_cast<std::size_t>(count);
    }

    std::size_t listSize(const char* diagnostic = "Truncated stage-two schedule list")
    {
        const auto count = next();
        if (count < 0 || static_cast<uint64_t>(count) > rows_.size())
            throw std::invalid_argument(diagnostic);
        return static_cast<std::size_t>(count);
    }

    bool nextIs(int64_t value) const { return !rows_.empty() && rows_.front() == value; }

    OperationId operation() { return lookup(graph_.operations()); }
    ValueId value() { return lookup(graph_.values()); }

    NodeId node()
    {
        const auto id = next();
        if (id < -1)
            throw std::invalid_argument("Invalid stage-two node reference");
        return id == -1 ? noNode : static_cast<NodeId>(id);
    }

    template<typename Item, typename Decode>
    std::vector<Item> list(Decode&& decode)
    {
        const auto count = listSize();
        std::vector<Item> result;
        result.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            result.push_back(decode());
        return result;
    }

    void finish() const
    {
        if (!rows_.empty())
            throw std::invalid_argument("Trailing data in stage-two schedule");
    }

private:
    template<typename Id>
    Id lookup(std::span<const Id> items)
    {
        const auto local = size();
        if (local == 0 || local > items.size())
            throw std::invalid_argument("Invalid stage-two graph-local reference");
        return items[local - 1];
    }

    const Graph& graph_;
    std::span<const int64_t> rows_;
};
} // namespace

void publishSchedule(Graph& graph, const Schedule& schedule)
{
    const bool eventTwoLayer = schedule.partitionMode == PartitionMode::EventTwoLayer;
    if (!schedule.cacheGroups || schedule.cacheGroups > 64 || schedule.simThreads % schedule.cacheGroups || !schedule.simThreads ||
        schedule.simThreads > 256 || (schedule.simThreads > 1 && !eventTwoLayer) ||
        (schedule.mtasks && (schedule.simThreads == 1 || schedule.mtasks->simThreads != schedule.simThreads)))
        throw std::invalid_argument("Invalid stage-two simulation thread configuration");
    if (schedule.eventContract && !eventTwoLayer)
        throw std::invalid_argument("Stage-two event contraction requires event-two-layer mode");
    if (eventTwoLayer && !schedule.capacity)
        throw std::invalid_argument("Stage-two event-two-layer requires positive capacity");
    if (eventTwoLayer && schedule.cones.activityDrivenOutputs)
        throw std::invalid_argument("Stage-two event-two-layer forbids activity-driven outputs");
    if (eventTwoLayer) {
        EventVerification verification;
        checkEventDecodeFamilies(graph, schedule, verification);
        if (!verification.diagnostics.empty())
            throw std::invalid_argument(verification.diagnostics.front());
    }
    const LocalIds ids(graph);
    const auto operation = [&](OperationId id) {
        const auto local = ids.operations.at(id.index);
        if (!local || graph.operations()[local - 1] != id)
            throw std::invalid_argument("Missing operation in stage-two checkpoint");
        return local;
    };
    const auto value = [&](ValueId id) {
        const auto local = ids.values.at(id.index);
        if (!local || graph.values()[local - 1] != id)
            throw std::invalid_argument("Missing value in stage-two checkpoint");
        return local;
    };
    std::size_t count = 13 + graph.operations().size() + schedule.cones.event.size() +
        schedule.cones.output.size() + schedule.cones.visible.size() + 2 * schedule.units.size() +
        schedule.compute.size() + 3 * schedule.copies.size();
    for (const auto& node : schedule.nodes) {
        if (eventTwoLayer && (!node.snEvent || node.snEvent->kind == EventKind::Empty))
            throw std::invalid_argument("Stage-two supernode event cannot be missing or ∅");
        count += 4 + (eventTwoLayer ? node.snEvent->detectors.size() : node.gate.size()) + node.members.size();
    }
    for (const auto& state : schedule.states)
        count += 4 + state.readers.size() + state.writers.size() + state.nba.size();
    for (const auto& boundary : schedule.boundaries)
        count += 4 + boundary.consumers.size();
    Rows rows;
    rows.reserve(count);
    rows.push_back(version);
    rows.push_back(static_cast<int64_t>(schedule.capacity));
    rows.push_back(static_cast<int64_t>(schedule.partitionMode));
    appendList(rows, graph.operations(), [&](OperationId op) {
        return static_cast<int64_t>(schedule.cones.operations.at(op));
    });
    appendList(rows, schedule.cones.event, operation);
    appendList(rows, schedule.cones.output, operation);
    appendList(rows, schedule.cones.visible, value);

    rows.push_back(static_cast<int64_t>(schedule.units.size()));
    for (const auto unit : schedule.units) {
        rows.push_back(1);
        rows.push_back(operation(unit));
    }
    rows.push_back(static_cast<int64_t>(schedule.nodes.size()));
    for (const auto& node : schedule.nodes) {
        rows.push_back(nodeRowMarker);
        if (eventTwoLayer) {
            rows.push_back(eventKindBase + static_cast<int64_t>(node.snEvent->kind));
            appendList(rows, node.snEvent->detectors, operation);
        } else {
            rows.push_back(static_cast<int64_t>(node.kind));
            appendList(rows, node.gate, operation);
        }
        appendList(rows, node.members, operation);
    }
    appendList(rows, schedule.compute, encodeNode);

    rows.push_back(static_cast<int64_t>(schedule.states.size()));
    for (const auto& state : schedule.states) {
        rows.push_back(operation(state.declaration));
        appendList(rows, state.readers, encodeNode);
        appendList(rows, state.writers, encodeNode);
        appendList(rows, state.nba, operation);
    }
    rows.push_back(static_cast<int64_t>(schedule.boundaries.size()));
    for (const auto& boundary : schedule.boundaries) {
        rows.push_back(value(boundary.value));
        rows.push_back(encodeNode(boundary.producer));
        rows.push_back((boundary.event ? 1 : 0) | (boundary.output ? 2 : 0) | (boundary.nba ? 4 : 0));
        appendList(rows, boundary.consumers, encodeNode);
    }
    rows.push_back(static_cast<int64_t>(schedule.copies.size()));
    for (const auto& copy : schedule.copies) {
        rows.push_back(operation(copy.original));
        rows.push_back(operation(copy.copy));
        rows.push_back(encodeNode(copy.destination));
    }
    if (schedule.simThreads > 1 || schedule.threadsDpi != ThreadsDpi::None) {
        if (schedule.cacheGroups > 1) {
            rows.push_back(topologyMarker);
            rows.push_back(schedule.cacheGroups);
        }
        rows.push_back(threadsMarker);
        rows.push_back(static_cast<int64_t>(schedule.simThreads));
        rows.push_back(static_cast<int64_t>(schedule.threadsDpi));
        rows.push_back(schedule.mtasks.has_value());
        if (const auto& plan = schedule.mtasks) {
            rows.push_back(plan->criticalPathCost);
            rows.push_back(plan->dagEdges);
            rows.push_back(plan->tasks.size());
            for (const auto& task : plan->tasks) {
                rows.push_back(task.thread);
                rows.push_back(task.slotCount);
                rows.push_back(task.cost);
                rows.push_back(task.hasTop);
                rows.push_back(task.waits.size());
                for (const auto& wait : task.waits) {
                    rows.push_back(wait.thread);
                    rows.push_back(wait.step);
                }
            }
            const bool hasMeta = plan->freezeSchedule ||
                plan->placementMode != PlacementMode::LegacyFallback ||
                std::ranges::any_of(plan->tasks, [](const MTask& task) {
                    return task.homeCcd != 0 || task.bLevel != 0;
                });
            if (hasMeta) {
                rows.push_back(mtaskMetaMarker);
                rows.push_back(static_cast<int64_t>(plan->freezeSchedule ? 1 : 0));
                rows.push_back(static_cast<int64_t>(plan->placementMode));
                rows.push_back(static_cast<int64_t>(plan->tasks.size()));
                for (const auto& task : plan->tasks) {
                    rows.push_back(static_cast<int64_t>(task.homeCcd));
                    rows.push_back(static_cast<int64_t>(task.bLevel));
                }
            }
        }
    }
    if (schedule.decodeFamilies.empty()) {
        graph.eraseMetadata(decodeKey);
    } else {
        std::vector<NodeId> owners(schedule.decodeFamilies.size(), noNode);
        for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
            if (eventTwoLayer) {
                for (const auto family : schedule.nodes[node].decodeFamilies)
                    owners.at(family) = node;
            } else if (schedule.nodes[node].decodeFamily) {
                owners.at(*schedule.nodes[node].decodeFamily) = node;
            }
        }
        Rows decode{static_cast<int64_t>(schedule.decodeFamilies.size())};
        for (std::size_t i = 0; i < schedule.decodeFamilies.size(); ++i) {
            const auto& family = schedule.decodeFamilies[i];
            decode.push_back(encodeNode(owners[i]));
            decode.push_back(value(family.input));
            decode.push_back(static_cast<int64_t>(family.rows.size()));
            for (const auto& entry : family.rows) {
                decode.push_back(std::bit_cast<int64_t>(entry.constant));
                decode.push_back(operation(entry.operation));
                decode.push_back(value(entry.result));
            }
        }
        graph.setMetadata(decodeKey, std::move(decode));
    }
    graph.setMetadata(epsilonKey, schedule.epsilon);
    if (const auto& metrics = schedule.duplicateMetrics) {
        const auto& a = metrics->before;
        const auto& b = metrics->after;
        graph.setMetadata(duplicateCountsKey, Rows{
            static_cast<int64_t>(a.nodes), static_cast<int64_t>(a.edges), static_cast<int64_t>(a.publishedValues),
            static_cast<int64_t>(b.nodes), static_cast<int64_t>(b.edges), static_cast<int64_t>(b.publishedValues),
            static_cast<int64_t>(metrics->addedOperations), static_cast<int64_t>(metrics->removedNodes),
            static_cast<int64_t>(metrics->absorbedConsumers), static_cast<int64_t>(metrics->scratchBytes),
        });
    } else {
        graph.eraseMetadata(duplicateCountsKey);
    }
    if (schedule.cones.activityDrivenOutputs)
        graph.setMetadata(activityDrivenOutputsKey, true);
    else
        graph.eraseMetadata(activityDrivenOutputsKey);
    if (schedule.unboundedWrites)
        graph.setMetadata(unboundedWritesKey, true);
    else
        graph.eraseMetadata(unboundedWritesKey);
    if (schedule.partitionMode == PartitionMode::Pack)
        graph.setMetadata(packKey, true);
    else
        graph.eraseMetadata(packKey);
    if (schedule.eventContract)
        graph.setMetadata(eventContractKey, true);
    else
        graph.eraseMetadata(eventContractKey);
    if ((schedule.partitionMode == PartitionMode::Semantic || eventTwoLayer) &&
        schedule.semanticOwners.size() == schedule.units.size())
        graph.setMetadata(semanticKey, Rows(schedule.semanticOwners.begin(), schedule.semanticOwners.end()));
    else
        graph.eraseMetadata(semanticKey);
    graph.eraseMetadata(nodeEventsKey);
    Rows oversized;
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        if (const auto weight = schedule.nodes[node].oversizedSemanticRoots) {
            oversized.push_back(encodeNode(node));
            oversized.push_back(static_cast<int64_t>(weight));
        }
    }
    if (oversized.empty())
        graph.eraseMetadata(semanticOversizedKey);
    else
        graph.setMetadata(semanticOversizedKey, std::move(oversized));
    graph.setMetadata(checkpointMetadata, std::move(rows));
}

Schedule readSchedule(const Graph& graph)
{
    const auto metadata = graph.metadata();
    const auto entry = std::ranges::find(metadata, checkpointMetadata, &AttrKV::key);
    const auto* rows = entry == metadata.end() ? nullptr : std::get_if<Rows>(&entry->value);
    if (!rows)
        throw std::invalid_argument("Missing stage-two schedule for " + graph.symbol());
    Reader reader(graph, *rows);
    const auto storedVersion = reader.next();
    if (storedVersion == 1)
        throw std::invalid_argument("Stage-two schedule v1 is unsupported. Regenerate v2 from stage one");
    if (storedVersion != version)
        throw std::invalid_argument("Unsupported stage-two schedule version");
    Schedule result;
    result.capacity = reader.size();
    const auto mode = reader.next();
    if (mode < 0 || mode > static_cast<int64_t>(PartitionMode::EventTwoLayer))
        throw std::invalid_argument("Invalid stage-two partition mode");
    result.partitionMode = static_cast<PartitionMode>(mode);
    const bool eventTwoLayer = result.partitionMode == PartitionMode::EventTwoLayer;
    if (const auto setting = graph.metadata(eventContractKey)) {
        const auto* enabled = std::get_if<bool>(&*setting);
        if (!eventTwoLayer || !enabled || !*enabled)
            throw std::invalid_argument("Invalid stage-two event contraction setting");
        result.eventContract = true;
    }
    if (eventTwoLayer && !result.capacity)
        throw std::invalid_argument("Stage-two event-two-layer requires positive capacity");
    if (const auto setting = graph.metadata(activityDrivenOutputsKey)) {
        const auto* enabled = std::get_if<bool>(&*setting);
        if (!enabled)
            throw std::invalid_argument("Invalid stage-two activity-driven outputs setting");
        result.cones.activityDrivenOutputs = *enabled;
    }
    if (eventTwoLayer && result.cones.activityDrivenOutputs)
        throw std::invalid_argument("Stage-two event-two-layer forbids activity-driven outputs");
    result.cones.outputPhaseLocal = eventTwoLayer;
    if (const auto setting = graph.metadata(unboundedWritesKey)) {
        const auto* enabled = std::get_if<bool>(&*setting);
        if (!enabled)
            throw std::invalid_argument("Invalid stage-two unbounded writes setting");
        result.unboundedWrites = *enabled;
    }
    const auto epsilon = graph.metadata(epsilonKey);
    const auto* budget = epsilon ? std::get_if<double>(&*epsilon) : nullptr;
    if (!budget)
        throw std::invalid_argument("Missing stage-two duplication budget");
    result.epsilon = *budget;
    if (const auto counts = graph.metadata(duplicateCountsKey)) {
        const auto* countRows = std::get_if<Rows>(&*counts);
        if (!countRows || countRows->size() != 10)
            throw std::invalid_argument("Invalid stage-two duplication census");
        Reader metrics(graph, *countRows);
        auto& entry = result.duplicateMetrics.emplace();
        entry.before = {metrics.size(), metrics.size(), metrics.size()};
        entry.after = {metrics.size(), metrics.size(), metrics.size()};
        entry.addedOperations = metrics.size();
        entry.removedNodes = metrics.size();
        entry.absorbedConsumers = metrics.size();
        entry.scratchBytes = metrics.size();
    }
    if (reader.listSize() != graph.operations().size())
        throw std::invalid_argument("Stage-two cone ownership has the wrong operation count");
    for (const auto operation : graph.operations()) {
        const auto owner = reader.size();
        if (owner > static_cast<std::size_t>(Cone::Compute))
            throw std::invalid_argument("Invalid stage-two cone owner");
        result.cones.operations.emplace(operation, static_cast<Cone>(owner));
    }
    const auto readOperation = [&] { return reader.operation(); };
    const auto readValue = [&] { return reader.value(); };
    const auto readNode = [&] { return reader.node(); };
    const auto readOperations = [&] { return reader.list<OperationId>(readOperation); };
    result.cones.event = readOperations();
    result.cones.output = readOperations();
    result.cones.visible = reader.list<ValueId>(readValue);
    if (eventTwoLayer) {
        auto classified = classifyConesForAnalysis(graph, 1, false, true);
        if (classified.output != result.cones.output || classified.visible != result.cones.visible)
            throw std::invalid_argument(
                "Stage-two Output phase disagrees with the graph. Regenerate v2 from stage one");
        result.cones.outputPublications = std::move(classified.outputPublications);
        result.cones.outputRecomputable = std::move(classified.outputRecomputable);
    }
    result.units = reader.list<OperationId>([&] {
        if (reader.listSize() != 1)
            throw std::invalid_argument("Stage-two coarsening unit must contain one operation");
        return reader.operation();
    });
    const auto nodeCount = reader.listSize("Invalid stage-two node count");
    result.nodes.reserve(nodeCount);
    const auto identities = eventTwoLayer && nodeCount != 0
        ? std::optional(collectDetectorIdentities(graph)) : std::nullopt;
    for (std::size_t i = 0; i < nodeCount; ++i) {
        if (!reader.nextIs(nodeRowMarker))
            throw std::invalid_argument("Invalid stage-two node count");
        reader.next();
        const auto kind = reader.next();
        const bool legacyKind = kind >= 0 && kind < eventKindBase;
        if (eventTwoLayer) {
            if (legacyKind)
                throw std::invalid_argument("Stage-two node row shape disagrees with event-two-layer mode");
            if (kind == eventKindBase + static_cast<int64_t>(EventKind::Empty))
                throw std::invalid_argument("Stage-two supernode event cannot be ∅");
            const bool gated = kind == eventKindBase + static_cast<int64_t>(EventKind::Gate);
            if (!gated && kind != eventKindBase + static_cast<int64_t>(EventKind::Top))
                throw std::invalid_argument("Invalid stage-two supernode event kind");
            auto detectors = readOperations();
            if (gated == detectors.empty())
                throw std::invalid_argument("Invalid stage-two supernode event detector count");
            OperationId previous;
            for (const auto detector : detectors) {
                const auto* identity = identities->find(detector);
                if (!identity || identity->representative != detector ||
                    (previous && previous.index >= detector.index))
                    throw std::invalid_argument("Invalid stage-two canonical detector list");
                previous = detector;
            }
            auto& node = result.nodes.emplace_back();
            node.snEvent = Event{gated ? EventKind::Gate : EventKind::Top, std::move(detectors)};
            node.members = readOperations();
            if (node.members.empty())
                throw std::invalid_argument("Invalid stage-two supernode event member count");
            setEventNodeLegacyFields(graph, node);
        } else {
            if (!legacyKind)
                throw std::invalid_argument("Stage-two node row shape disagrees with legacy mode");
            result.nodes.push_back(Node{static_cast<NodeKind>(kind), readOperations(), readOperations()});
        }
    }
    if (reader.nextIs(nodeRowMarker))
        throw std::invalid_argument("Invalid stage-two node count");
    if (const auto setting = graph.metadata(packKey)) {
        const auto* enabled = std::get_if<bool>(&*setting);
        if (!enabled || !*enabled || result.partitionMode != PartitionMode::Pack)
            throw std::invalid_argument("Invalid stage-two pack setting");
    }
    const auto semantic = std::ranges::find(metadata, semanticKey, &AttrKV::key);
    const bool semanticMode = result.partitionMode == PartitionMode::Semantic || eventTwoLayer;
    if (semantic != metadata.end()) {
        const auto* roots = std::get_if<Rows>(&semantic->value);
        if (!semanticMode || !roots || roots->size() != result.units.size())
            throw std::invalid_argument("Invalid stage-two semantic ownership");
        result.semanticOwners.reserve(roots->size());
        for (const auto root : *roots) {
            if (eventTwoLayer && root == noSemanticOwner) {
                result.semanticOwners.push_back(noSemanticOwner);
                continue;
            }
            if (root < 0 || static_cast<uint64_t>(root) >= roots->size() ||
                root >= UINT32_MAX || (*roots)[root] != root)
                throw std::invalid_argument("Invalid stage-two semantic root");
            result.semanticOwners.push_back(static_cast<uint32_t>(root));
        }
    } else if (semanticMode && !result.nodes.empty()) {
        throw std::invalid_argument("Missing stage-two semantic ownership");
    }
    if (const auto setting = graph.metadata(semanticOversizedKey)) {
        const auto* weights = std::get_if<Rows>(&*setting);
        if (!weights || weights->empty() || weights->size() % 2 != 0 ||
            (result.partitionMode != PartitionMode::Semantic && !result.eventContract))
            throw std::invalid_argument("Invalid stage-two oversized semantic clusters");
        Reader clusters(graph, *weights);
        for (std::size_t i = 0; i < weights->size(); i += 2) {
            const auto node = clusters.node();
            const auto weight = clusters.size();
            if (node >= result.nodes.size() || result.nodes[node].oversizedSemanticRoots ||
                weight <= result.capacityLimit() || weight > result.nodes[node].members.size())
                throw std::invalid_argument("Invalid stage-two oversized semantic cluster");
            result.nodes[node].oversizedSemanticRoots = weight;
        }
    }
    result.compute = reader.list<NodeId>(readNode);
    result.states = reader.list<State>([&] {
        return State{readOperation(), reader.list<NodeId>(readNode), reader.list<NodeId>(readNode),
                     readOperations()};
    });
    result.boundaries = reader.list<Boundary>([&] {
        Boundary boundary;
        boundary.value = readValue();
        boundary.producer = readNode();
        const auto flags = reader.size();
        if (flags > 7)
            throw std::invalid_argument("Invalid stage-two boundary flags");
        boundary.event = (flags & 1) != 0;
        boundary.output = (flags & 2) != 0;
        boundary.nba = (flags & 4) != 0;
        boundary.consumers = reader.list<NodeId>(readNode);
        return boundary;
    });
    result.copies = reader.list<Copy>([&] { return Copy{readOperation(), readOperation(), readNode()}; });
    if (reader.nextIs(topologyMarker)) {
        reader.next();
        result.cacheGroups = reader.size();
        if (!result.cacheGroups || result.cacheGroups > 64 || !reader.nextIs(threadsMarker))
            throw std::invalid_argument("Invalid cache topology");
    }
    if (reader.nextIs(threadsMarker)) {
        reader.next();
        result.simThreads = reader.size();
        const auto dpi = reader.size();
        const auto planned = reader.size();
        if (result.simThreads % result.cacheGroups || !result.simThreads || result.simThreads > 256 || dpi > 1 || planned > 1 ||
            (result.simThreads > 1 && !eventTwoLayer) || (planned && result.simThreads == 1))
            throw std::invalid_argument("Invalid stage-two simulation thread configuration");
        result.threadsDpi = static_cast<ThreadsDpi>(dpi);
        if (planned) {
            auto& plan = result.mtasks.emplace();
            plan.simThreads = result.simThreads;
            plan.criticalPathCost = reader.size();
            plan.dagEdges = reader.size();
            std::vector<uint32_t> steps(plan.simThreads);
            std::vector<uint64_t> work(plan.simThreads);
            std::size_t slot = 0;
            const auto count = reader.listSize();
            for (std::size_t i = 0; i < count; ++i) {
                auto& task = plan.tasks.emplace_back();
                const auto thread = reader.size();
                task.slotCount = reader.size();
                task.cost = reader.size();
                const auto top = reader.size();
                if (thread >= plan.simThreads || top > 1 || !task.cost || !task.slotCount ||
                    task.slotCount > result.compute.size() - slot)
                    throw std::invalid_argument("Invalid stage-two MTask");
                task.id = i;
                task.thread = thread;
                task.hasTop = top;
                task.slotBegin = slot;
                slot += task.slotCount;
                task.waits = reader.list<MTaskWait>([&] {
                    const auto producer = reader.size();
                    const auto step = reader.size();
                    if (producer >= steps.size() || producer == thread || !step || step > steps[producer])
                        throw std::invalid_argument("Invalid stage-two MTask wait");
                    return MTaskWait{static_cast<uint32_t>(producer), static_cast<uint32_t>(step)};
                });
                task.step = ++steps[thread];
                plan.crossThreadWaits += task.waits.size();
                plan.totalCost += task.cost;
                work[thread] += task.cost;
            }
            if (slot != result.compute.size())
                throw std::invalid_argument("Incomplete stage-two MTask schedule");
            plan.maxThreadCost = std::ranges::max(work);
            if (reader.nextIs(mtaskMetaMarker)) {
                reader.next();
                const auto freeze = reader.size();
                const auto modeVal = reader.size();
                const auto metaCount = reader.size();
                if (freeze > 1 || modeVal > static_cast<std::size_t>(PlacementMode::LegacyFallback) ||
                    metaCount != plan.tasks.size())
                    throw std::invalid_argument("Invalid stage-two MTask metadata");
                plan.freezeSchedule = freeze != 0;
                plan.placementMode = static_cast<PlacementMode>(modeVal);
                for (std::size_t i = 0; i < metaCount; ++i) {
                    plan.tasks[i].homeCcd = static_cast<uint32_t>(reader.size());
                    plan.tasks[i].bLevel = static_cast<uint64_t>(reader.size());
                }
            }
        }
    }
    reader.finish();
    const auto decodeEntry = std::ranges::find(metadata, decodeKey, &AttrKV::key);
    if (decodeEntry != metadata.end()) {
        const auto* decodeRows = std::get_if<Rows>(&decodeEntry->value);
        if (!decodeRows)
            throw std::invalid_argument("Invalid stage-two decoder checkpoint");
        Reader decode(graph, *decodeRows);
        const auto count = decode.listSize();
        result.decodeFamilies.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const auto node = decode.node();
            if (node >= result.nodes.size())
                throw std::invalid_argument("Invalid stage-two decoder ownerBox " + std::to_string(node));
            auto& owner = result.nodes[node];
            if (!eventTwoLayer &&
                (owner.decodeFamily || owner.kind != NodeKind::Combinational || !owner.gate.empty()))
                throw std::invalid_argument("Invalid stage-two decoder node");
            DecodeFamily family{.input = decode.value(), .rows = decode.list<DecodeRow>([&] {
                return DecodeRow{std::bit_cast<uint64_t>(decode.next()), decode.operation(), decode.value()};
            })};
            const auto minimumRows = eventTwoLayer ? 1 : minDecodeRows;
            if (family.rows.size() < minimumRows ||
                std::ranges::adjacent_find(family.rows, std::greater_equal{}, &DecodeRow::constant) != family.rows.end())
                throw std::invalid_argument("Invalid stage-two decoder rows");
            if (eventTwoLayer) {
                owner.decodeFamilies.push_back(i);
            } else {
                if (family.rows.size() != owner.members.size())
                    throw std::invalid_argument("Legacy stage-two decoder requires an exclusive owner box");
                owner.decodeFamily = i;
            }
            result.decodeFamilies.push_back(std::move(family));
        }
        decode.finish();
    }
    if (eventTwoLayer && !result.decodeFamilies.empty()) {
        EventVerification verification;
        checkEventDecodeFamilies(graph, result, verification);
        if (!verification.diagnostics.empty())
            throw std::invalid_argument(verification.diagnostics.front());
    }
    return result;
}

} // namespace wolvrix::lib::transform::partition
