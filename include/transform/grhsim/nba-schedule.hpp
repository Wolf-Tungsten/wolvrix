#ifndef WOLVRIX_TRANSFORM_GRHSIM_NBA_SCHEDULE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_NBA_SCHEDULE_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::grhsim {

struct EventGate {
    std::vector<core::ValueId> edges;
    bool unconditional = false;
    bool operator==(const EventGate&) const = default;
};

enum class ComputeKind { Combination, Write, Call };

struct ComputeSupernode {
    std::string owner;
    ComputeKind kind;
    std::optional<EventGate> gate;
};

struct NbaBlock {
    std::size_t priority;
    std::vector<core::ValueId> edges;
    bool levelSensitive;
    std::vector<core::OperationId> writers;
};

struct NbaSchedule {
    core::DesignStamp stamp;
    std::vector<ComputeSupernode> compute;
    std::vector<NbaBlock> blocks;
};

const NbaSchedule* findNbaSchedule(const core::SessionStore* session, const core::Graph& graph);
const NbaSchedule& requireNbaSchedule(const core::SessionStore* session, const core::Graph& graph);

} // namespace wolvrix::lib::transform::grhsim

#endif
