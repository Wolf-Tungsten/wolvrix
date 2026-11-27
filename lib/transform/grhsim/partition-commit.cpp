#include "transform/grhsim/partition-commit.hpp"

#include "dialect/grh/ops.hpp"
#include "transform/grhsim/commit-schedule.hpp"

#include "partition-internal.hpp"

#include <map>
#include <tuple>

namespace wolvrix::lib::transform::grhsim {
namespace {
using namespace core;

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
    for (auto& [target, writers] : byTarget) {
        std::sort(writers.begin(), writers.end(), [](const auto& lhs, const auto& rhs) {
            return lhs.first < rhs.first;
        });
        for (std::size_t priority = 0; priority < writers.size(); ++priority) {
            const auto writer = writers[priority].second;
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
        schedule.blocks.push_back({key.priority, key.edges, key.levelSensitive, std::move(writers)});
    }
    return schedule;
}
} // namespace

const CommitSchedule& requireCommitSchedule(const core::SessionStore* session,
                                           const core::Graph& graph)
{
    const auto& schedule = core::requireSessionValue<CommitSchedule>(session, scheduleKey(graph));
    if (!schedule.stamp.matches(graph))
        throw std::invalid_argument("Commit schedule is stale. Run partition-commit for this graph.");
    return schedule;
}

PartitionCommitPass::PartitionCommitPass(PartitionCommitOptions options)
    : core::Pass("partition-commit", "partition-commit", "Partition state writes by priority and edges"),
      options_(std::move(options))
{
}

core::PassResult PartitionCommitPass::run()
{
    Graph* graph = nullptr;
    core::PassResult result;
    try {
        if (!session()) throw std::invalid_argument("Commit partitioning requires a session");
        graph = &detail::partitionGraph(design(), options_.top);
        const auto stage = simulationStage(*graph);
        if (stage != "compute-partitioned" && stage != "commit-partitioned")
            throw std::invalid_argument("Commit partitioning requires partition-compute");
        auto schedule = buildCommitSchedule(*graph);
        if (stage == "compute-partitioned") {
            graph->setMetadata("grhsim.commitPartitioned", true);
            result.changed = true;
        }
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
