#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_MTASK_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_MTASK_HPP

#include "core/wolvrix.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace wolvrix::lib::transform::partition {

struct Node;
struct Schedule;

uint64_t computeNodeCost(const core::Graph& graph, const Node& node);

struct MTaskWait {
    uint32_t thread = 0;
    uint32_t step = 0;
    bool operator==(const MTaskWait&) const = default;
};

struct MTask {
    uint32_t id = 0;
    uint32_t thread = 0;
    uint32_t step = 0; // One-based on this thread.
    std::size_t slotBegin = 0;
    std::size_t slotCount = 0; // Real entries in Schedule::compute, without padding.
    uint64_t cost = 0;
    bool hasTop = false;
    std::vector<MTaskWait> waits;
    bool operator==(const MTask&) const = default;
};

struct MTaskSchedule {
    std::size_t simThreads = 1;
    std::vector<MTask> tasks;
    uint64_t totalCost = 0;
    uint64_t criticalPathCost = 0;
    uint64_t maxThreadCost = 0;
    std::size_t dagEdges = 0;
    std::size_t crossThreadWaits = 0;
    bool operator==(const MTaskSchedule&) const = default;
};

// Two publishers may share a non-atomic destination only if they are
// ordered in every projection that retains both. Task IDs are topological.
class MTaskOrder {
public:
    void include(const std::vector<std::vector<std::size_t>>& predecessors, const std::vector<bool>& keep);
    bool ordered(std::size_t a, std::size_t b) const;

private:
    std::size_t words_ = 0;
    std::vector<std::uint64_t> rows_;
};

// Include all slots of retained tasks, since disabled slots can share dispatch bytes.
std::vector<std::vector<std::size_t>> projectMTaskPredecessors(const core::Graph& graph, const Schedule& schedule,
                                                              const std::vector<bool>& keep,
                                                              std::optional<std::size_t> inactiveReader = std::nullopt);
void planMTasks(const core::Graph& graph, Schedule& schedule);

} // namespace wolvrix::lib::transform::partition

#endif
