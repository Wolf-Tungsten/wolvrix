#include "transform/grhsim-partition/partition.hpp"

#include "core/detail/serialization_ids.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
using Rows = std::vector<int64_t>;
constexpr int64_t version = 1;
constexpr std::string_view epsilonKey = "grhsim.partition.epsilon";
constexpr std::string_view duplicateCountsKey = "grhsim.partition.duplicate-counts";
constexpr std::string_view decodeKey = "grhsim.partition.decode-families";
constexpr std::string_view activityDrivenOutputsKey = "grhsim.partition.activity-driven-outputs";
constexpr std::string_view unboundedWritesKey = "grhsim.partition.unbounded-writes";
constexpr std::string_view packKey = "grhsim.partition.pack";
constexpr std::string_view semanticKey = "grhsim.partition.semantic-owners";
constexpr std::string_view semanticOversizedKey = "grhsim.partition.semantic-oversized";
constexpr std::string_view nodeEventsKey = "grhsim.partition.sn-events";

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

    std::size_t listSize()
    {
        const auto count = size();
        if (count > rows_.size())
            throw std::invalid_argument("Truncated stage-two schedule list");
        return count;
    }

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
    std::size_t count = 12 + graph.operations().size() + schedule.cones.event.size() +
        schedule.cones.output.size() + schedule.cones.visible.size() + 2 * schedule.units.size() +
        schedule.compute.size() + 3 * schedule.copies.size();
    for (const auto& node : schedule.nodes)
        count += 3 + node.gate.size() + node.members.size();
    for (const auto& state : schedule.states)
        count += 4 + state.readers.size() + state.writers.size() + state.nba.size();
    for (const auto& boundary : schedule.boundaries)
        count += 4 + boundary.consumers.size();
    Rows rows;
    rows.reserve(count);
    rows.push_back(version);
    rows.push_back(static_cast<int64_t>(schedule.capacity));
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
        rows.push_back(static_cast<int64_t>(node.kind));
        appendList(rows, node.gate, operation);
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
    if (schedule.decodeFamilies.empty()) {
        graph.eraseMetadata(decodeKey);
    } else {
        std::vector<NodeId> owners(schedule.decodeFamilies.size(), noNode);
        for (NodeId node = 0; node < schedule.nodes.size(); ++node)
            if (schedule.nodes[node].decodeFamily)
                owners.at(*schedule.nodes[node].decodeFamily) = node;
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
    const bool eventTwoLayer = schedule.partitionMode == PartitionMode::EventTwoLayer;
    if (schedule.partitionMode == PartitionMode::Semantic || eventTwoLayer)
        graph.setMetadata(semanticKey, Rows(schedule.semanticOwners.begin(), schedule.semanticOwners.end()));
    else
        graph.eraseMetadata(semanticKey);
    if (eventTwoLayer) {
        Rows events{static_cast<int64_t>(schedule.nodes.size())};
        for (const auto& node : schedule.nodes) {
            const auto& event = node.snEvent.value();
            events.push_back(static_cast<int64_t>(event.kind));
            appendList(events, event.detectors, operation);
        }
        graph.setMetadata(nodeEventsKey, std::move(events));
    } else {
        graph.eraseMetadata(nodeEventsKey);
    }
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
    if (reader.next() != version)
        throw std::invalid_argument("Unsupported stage-two schedule version");
    Schedule result;
    if (const auto setting = graph.metadata(activityDrivenOutputsKey)) {
        const auto* enabled = std::get_if<bool>(&*setting);
        if (!enabled)
            throw std::invalid_argument("Invalid stage-two activity-driven outputs setting");
        result.cones.activityDrivenOutputs = *enabled;
    }
    result.capacity = reader.size();
    if (const auto setting = graph.metadata(unboundedWritesKey)) {
        const auto* enabled = std::get_if<bool>(&*setting);
        if (!enabled)
            throw std::invalid_argument("Invalid stage-two unbounded writes setting");
        result.unboundedWrites = *enabled;
    }
    if (const auto setting = graph.metadata(packKey)) {
        const auto* enabled = std::get_if<bool>(&*setting);
        if (!enabled || !*enabled)
            throw std::invalid_argument("Invalid stage-two pack setting");
        result.partitionMode = PartitionMode::Pack;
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
    result.units = reader.list<OperationId>([&] {
        if (reader.listSize() != 1)
            throw std::invalid_argument("Stage-two coarsening unit must contain one operation");
        return reader.operation();
    });
    const auto nodeEvents = std::ranges::find(metadata, nodeEventsKey, &AttrKV::key);
    if (nodeEvents != metadata.end()) {
        if (result.partitionMode == PartitionMode::Pack || result.capacity != 1)
            throw std::invalid_argument("Invalid stage-two event partition capacity or mode");
        result.partitionMode = PartitionMode::EventTwoLayer;
    }
    for (const auto& attr : metadata) {
        if (attr.key != semanticKey)
            continue;
        const auto* roots = std::get_if<Rows>(&attr.value);
        if (!roots || roots->size() != result.units.size() || result.partitionMode == PartitionMode::Pack)
            throw std::invalid_argument("Invalid stage-two semantic ownership");
        if (result.partitionMode != PartitionMode::EventTwoLayer)
            result.partitionMode = PartitionMode::Semantic;
        result.semanticOwners.reserve(roots->size());
        for (const auto root : *roots) {
            if (result.partitionMode == PartitionMode::EventTwoLayer && root == noSemanticOwner) {
                result.semanticOwners.push_back(noSemanticOwner);
                continue;
            }
            if (root < 0 || static_cast<uint64_t>(root) >= roots->size() ||
                root >= UINT32_MAX || (*roots)[root] != root)
                throw std::invalid_argument("Invalid stage-two semantic root");
            result.semanticOwners.push_back(static_cast<uint32_t>(root));
        }
    }
    result.nodes = reader.list<Node>([&] {
        const auto kind = reader.size();
        if (kind > static_cast<std::size_t>(NodeKind::Call))
            throw std::invalid_argument("Invalid stage-two node kind");
        return Node{static_cast<NodeKind>(kind), readOperations(), readOperations()};
    });
    if (nodeEvents != metadata.end()) {
        const auto* eventRows = std::get_if<Rows>(&nodeEvents->value);
        if (!eventRows || result.semanticOwners.size() != result.units.size())
            throw std::invalid_argument("Invalid stage-two supernode events or ownership");
        Reader events(graph, *eventRows);
        if (events.listSize() != result.nodes.size())
            throw std::invalid_argument("Invalid stage-two supernode event count");
        for (auto& node : result.nodes) {
            const auto kind = events.size();
            if (kind > static_cast<std::size_t>(EventKind::Top))
                throw std::invalid_argument("Invalid stage-two supernode event kind");
            auto detectors = events.list<OperationId>([&] { return events.operation(); });
            if ((kind == static_cast<std::size_t>(EventKind::Gate)) != !detectors.empty())
                throw std::invalid_argument("Invalid stage-two supernode event detectors");
            node.snEvent = Event{static_cast<EventKind>(kind), std::move(detectors)};
        }
        events.finish();
    }
    if (const auto setting = graph.metadata(semanticOversizedKey)) {
        const auto* weights = std::get_if<Rows>(&*setting);
        if (!weights || weights->empty() || weights->size() % 2 != 0 ||
            result.partitionMode != PartitionMode::Semantic)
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
            if (node >= result.nodes.size() || result.nodes[node].decodeFamily ||
                result.nodes[node].kind != NodeKind::Combinational || !result.nodes[node].gate.empty())
                throw std::invalid_argument("Invalid stage-two decoder node");
            DecodeFamily family{.input = decode.value(), .rows = decode.list<DecodeRow>([&] {
                return DecodeRow{std::bit_cast<uint64_t>(decode.next()), decode.operation(), decode.value()};
            })};
            const auto minimumRows = result.partitionMode == PartitionMode::EventTwoLayer ? 1 : minDecodeRows;
            if (family.rows.size() < minimumRows ||
                family.rows.size() != result.nodes[node].members.size() ||
                std::ranges::adjacent_find(family.rows, std::greater_equal{}, &DecodeRow::constant) != family.rows.end())
                throw std::invalid_argument("Invalid stage-two decoder rows");
            result.nodes[node].decodeFamily = i;
            result.decodeFamilies.push_back(std::move(family));
        }
        decode.finish();
    }
    return result;
}

} // namespace wolvrix::lib::transform::partition
