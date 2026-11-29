#include "transform/grhsim/split-compute-commit.hpp"

#include "dialect/grh/ops.hpp"
#include "transform/grhsim/commit-schedule.hpp"

#include "../constant_index.hpp"
#include "partition-internal.hpp"

#include <map>
#include <tuple>

namespace wolvrix::lib::transform::grhsim {
namespace {
using namespace core;
using namespace detail;

std::string scheduleKey(const Graph& graph)
{
    return "grhsim.commitSchedule/" + std::to_string(graph.owner().instanceId()) + "/" +
           std::to_string(graph.id().index) + "/" + std::to_string(graph.id().generation);
}

bool pulseLess(ValueId left, ValueId right)
{
    return std::tie(left.index, left.generation) < std::tie(right.index, right.generation);
}

std::vector<ValueId> canonicalEdges(const Graph& graph, ValueId fire)
{
    std::vector<ValueId> pending{fire};
    std::unordered_set<ValueId, ValueIdHash> seen;
    std::vector<ValueId> edges;
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        if (!seen.insert(value).second) continue;
        const auto producer = graph.valueDef(value);
        if (!producer) throw std::invalid_argument("Commit fire has no producer");
        const auto kind = graph.opKind(producer);
        if (kind == dialect::grhsim::op::edgeDetect) {
            edges.push_back(value);
        } else if (kind == dialect::grh::op::assign || kind == dialect::grh::op::bitOr) {
            const auto inputs = graph.opOperands(producer);
            pending.insert(pending.end(), inputs.begin(), inputs.end());
        } else if (kind != dialect::grh::op::constant || !dialect::grhsim::isFire(graph, value)) {
            throw std::invalid_argument("Commit fire requires a disjunction of edge pulses");
        }
    }
    std::sort(edges.begin(), edges.end(), pulseLess);
    return edges;
}

struct BlockKey {
    std::size_t priority;
    bool levelSensitive;
    std::vector<ValueId> edges;

    bool operator<(const BlockKey& rhs) const
    {
        const auto prefix = std::tie(priority, levelSensitive);
        const auto otherPrefix = std::tie(rhs.priority, rhs.levelSensitive);
        if (prefix != otherPrefix) return prefix < otherPrefix;
        return std::lexicographical_compare(edges.begin(), edges.end(),
                                            rhs.edges.begin(), rhs.edges.end(), pulseLess);
    }
};

using WriteRange = std::pair<uint64_t, uint64_t>;

std::optional<WriteRange> staticWriteRange(const Graph& graph, OperationId writer,
                                           const LogicalType& target)
{
    const auto kind = graph.opKind(writer);
    if (kind != dialect::grhsim::op::registerWriteArrayPort &&
        kind != dialect::grhsim::op::registerWriteArrayMaskPort) return std::nullopt;
    const auto operands = graph.opOperands(writer);
    const auto indexCount = operands.size() -
        (kind == dialect::grhsim::op::registerWriteArrayMaskPort ? 4 : 3);
    uint64_t begin = 0;
    uint64_t leaves = target.width / target.leafWidth();
    for (std::size_t axis = 0; axis < indexCount; ++axis) {
        const auto extent = static_cast<uint64_t>(target.shape[axis]);
        const auto index = transform::detail::boundedSimulationConstantIndex(graph, operands[axis + 2]);
        if (!index || *index >= extent) return std::nullopt;
        leaves /= extent;
        begin += *index * leaves;
    }
    return WriteRange{begin, begin + leaves};
}

CommitSchedule buildCommitSchedule(const Graph& graph)
{
    using TargetWriters = std::vector<std::pair<int64_t, OperationId>>;
    std::unordered_map<OperationId, TargetWriters, OperationIdHash> byTarget;
    for (const auto op : graph.operations()) {
        if (!dialect::grhsim::isWriter(graph.opKind(op))) continue;
        const auto target = dialect::grhsim::writerTarget(graph, op);
        byTarget[target].emplace_back(readAttribute<int64_t>(graph, op, "writerOrder").value(), op);
    }

    std::unordered_map<ValueId, std::vector<ValueId>, ValueIdHash> events;
    std::map<BlockKey, std::vector<OperationId>> groups;
    const bool activityPartitioned = graph.metadata(kActivityPartitioned).has_value();
    for (auto& [target, writers] : byTarget) {
        std::sort(writers.begin(), writers.end(), [](const auto& lhs, const auto& rhs) {
            return lhs.first < rhs.first;
        });
        const auto targetType = dialect::grh::stateLogicalType(graph, target);
        std::size_t priority = 0;
        std::map<uint64_t, uint64_t> writtenRanges;
        bool previousMayOverlap = false;
        for (const auto& [writerOrder, writer] : writers) {
            // A run of statically disjoint writes can share a priority. An
            // uncertain range or overlap starts a new priority in writerOrder.
            const auto range = activityPartitioned && !targetType.shape.empty()
                ? staticWriteRange(graph, writer, targetType) : std::nullopt;
            bool newPriority = previousMayOverlap;
            if (range && !newPriority) {
                const auto next = writtenRanges.lower_bound(range->first);
                newPriority = (next != writtenRanges.end() && next->first < range->second) ||
                    (next != writtenRanges.begin() && std::prev(next)->second > range->first);
            }
            if (newPriority || (!range && !writtenRanges.empty())) {
                ++priority;
                writtenRanges.clear();
            }
            if (range) writtenRanges.emplace(range->first, range->second);
            previousMayOverlap = !range;
            const bool levelSensitive = graph.opKind(writer) == dialect::grhsim::op::latchWritePort;
            BlockKey key{priority, levelSensitive, {}};
            if (!levelSensitive) {
                const auto fire = graph.opOperands(writer).front();
                auto [position, inserted] = events.try_emplace(fire);
                if (inserted) position->second = canonicalEdges(graph, fire);
                key.edges = position->second;
            }
            groups[std::move(key)].push_back(writer);
        }
    }

    CommitSchedule schedule;
    schedule.blocks.reserve(groups.size());
    for (auto& [key, writers] : groups) {
        std::sort(writers.begin(), writers.end(), [](OperationId lhs, OperationId rhs) {
            return lhs.index < rhs.index;
        });
        auto& block = schedule.blocks.emplace_back(CommitBlock{
            key.priority, key.edges, key.levelSensitive, std::move(writers), {}});
        if (!activityPartitioned || key.levelSensitive) continue;
        std::unordered_map<std::string_view, std::size_t> shadowByOwner;
        for (const auto writer : block.writers) {
            const auto owner = ownerView(graph, writer)[1];
            const auto [entry, inserted] = shadowByOwner.try_emplace(owner, block.shadows.size());
            if (inserted) block.shadows.push_back({std::string(owner), {}});
            block.shadows[entry->second].writers.push_back(writer);
        }
    }
    return schedule;
}

void splitWriters(Graph& graph)
{
    const auto all = graph.operations();
    const std::vector<OperationId> operations(all.begin(), all.end());
    std::map<Owner, std::unordered_map<ValueId, ValueId, ValueIdHash>> clones;
    for (const auto writer : operations) {
        const auto kind = graph.opKind(writer);
        if (!dialect::grhsim::isWriter(kind)) continue;
        auto owner = core::readAttribute<Owner>(graph, writer, kPartition).value();
        owner[0] = "commit";
        auto& constants = clones[owner];
        const auto inputs = graph.opOperands(writer);
        std::vector<ValueId> replacements(inputs.begin(), inputs.end());
        // Slot zero is the Event pulse on clocked writers, and the enable on latches.
        const std::size_t begin = kind == dialect::grhsim::op::latchWritePort ? 0 : 1;
        for (std::size_t slot = begin; slot < replacements.size(); ++slot) {
            const auto input = replacements[slot];
            const auto producer = graph.valueDef(input);
            if (!producer || graph.opKind(producer) != dialect::grh::op::constant) continue;
            const auto [entry, inserted] = constants.try_emplace(input);
            if (inserted) {
                const auto clone = cloneOperation(graph, producer, {}, owner);
                entry->second = graph.opResults(clone).front();
            }
            replacements[slot] = entry->second;
        }
        rewirePartitionOperands(graph, writer, replacements);
        graph.setAttr(writer, kPartition, owner);
    }
}
} // namespace

const CommitSchedule& requireCommitSchedule(const core::SessionStore* session,
                                           const core::Graph& graph)
{
    const auto& schedule = core::requireSessionValue<CommitSchedule>(session, scheduleKey(graph));
    if (!schedule.stamp.matches(graph))
        throw std::invalid_argument("Commit schedule is stale. Run split-compute-commit for this graph.");
    return schedule;
}

SplitComputeCommitPass::SplitComputeCommitPass(SplitComputeCommitOptions options)
    : core::Pass("split-compute-commit", "split-compute-commit", "Split state writes into ordered Commit shadows"),
      options_(std::move(options))
{
}

core::PassResult SplitComputeCommitPass::run()
{
    Graph* graph = nullptr;
    core::PassResult result;
    try {
        if (!session()) throw std::invalid_argument("Compute/Commit split requires a session");
        graph = &detail::partitionGraph(design(), options_.top);
        const auto stage = simulationStage(*graph);
        if (stage != "activity-partitioned" && stage != "compute-partitioned" && stage != "commit-partitioned")
            throw std::invalid_argument("Compute/Commit split requires activity-partition");
        if (stage != "commit-partitioned") {
            result.changed = true;
            if (stage == "activity-partitioned") splitWriters(*graph);
            graph->setMetadata(kCommitPartitioned, true);
            detail::verifyPartitionResult(*graph);
        }
        auto schedule = buildCommitSchedule(*graph);
        schedule.stamp = core::DesignStamp::capture(*graph);
        session()->insert_or_assign(scheduleKey(*graph),
            std::make_unique<core::SessionSlotValue<CommitSchedule>>(std::move(schedule)));
    } catch (const std::exception& exception) {
        if (graph && result.changed) markExecutionFailed(*graph, id());
        error(exception.what(), graph ? graph->symbol() : std::string{});
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform::grhsim
