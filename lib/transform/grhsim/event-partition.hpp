#ifndef WOLVRIX_TRANSFORM_GRHSIM_EVENT_PARTITION_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EVENT_PARTITION_HPP

#include "partition-internal.hpp"
#include "transform/grhsim/nba-schedule.hpp"

namespace wolvrix::lib::transform::grhsim::detail {

bool pulseLess(ValueId left, ValueId right);
std::vector<ValueId> canonicalEdges(const Graph& graph, ValueId fire);
using WriteRange = std::pair<uint64_t, uint64_t>;
std::optional<WriteRange> staticWriteRange(const Graph& graph, OperationId writer,
                                          const LogicalType& target);
bool isEventCall(const Graph& graph, OperationId op);
bool isDelayedTask(const Graph& graph, OperationId op);
OperationId readState(const Graph& graph, OperationId op);

struct EventOperations {
    struct Writer {
        int64_t order;
        OperationId op;
        std::size_t gate;
    };

    explicit EventOperations(const Graph& graph);

    std::vector<EventGate> gates;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> gateOf;
    std::map<uint32_t, std::pair<OperationId, std::vector<Writer>>> states;
    std::unordered_set<OperationId, OperationIdHash> interleaved;
};

std::string verifyEventPartitions(const Graph& graph);
void recordEventPartitions(Graph& graph);
void recordEventPartitions(Graph& graph, const EventOperations& events);
void cacheEventOperations(core::SessionStore& session, const Graph& graph, EventOperations events);
EventOperations takeEventOperations(core::SessionStore& session, const Graph& graph);
void moveWritersToNba(Graph& graph, std::span<const OperationId> writers);

} // namespace wolvrix::lib::transform::grhsim::detail

#endif
