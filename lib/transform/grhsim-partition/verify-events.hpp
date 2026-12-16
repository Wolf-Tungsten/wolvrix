#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_VERIFY_EVENTS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_VERIFY_EVENTS_HPP

#include "transform/grhsim-partition/events.hpp"

namespace wolvrix::lib::transform::partition {

struct EventScheduleView {
    const Schedule& schedule;
    const EventAnalysis& analysis;
    const DetectorIdentities& identities;
    std::span<const NodeId> owners;
    std::span<const core::OperationId> nbaStates;
    std::span<const EventId> nodeEvents;
};

std::string_view eventCheckName(EventCheck check);
std::string describeEvent(const core::Graph& graph, const EventScheduleView& view, EventId event);
std::string describeMember(const core::Graph& graph, const EventScheduleView& view, NodeId node,
                           core::OperationId operation);
void verifyEventOrder(const core::Graph& graph, const Schedule& schedule,
                      const EventScheduleView& view, EventVerification& result);

} // namespace wolvrix::lib::transform::partition

#endif
