#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EVENTS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EVENTS_HPP

#include "transform/grhsim-partition/partition.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::partition {

using EventId = std::uint32_t;
using TopReasons = std::uint8_t;
inline constexpr EventId emptyEvent = 0;
inline constexpr EventId topEvent = 1;

enum class DetectorRootKind { InputPort, RegisterRead, LatchRead, Constant, Combinational, Other };

struct DetectorIdentity {
    core::ValueId source;
    core::ValueId root;
    core::OperationId representative;
    bool operator==(const DetectorIdentity&) const = default;
};

// Representatives are local to this graph and stand for (edge kind, root SSA value).
class DetectorIdentities {
public:
    const DetectorIdentity* find(core::OperationId detector) const noexcept;
    const auto& entries() const noexcept { return entries_; }
    const auto& copyHops() const noexcept { return copyHops_; }

private:
    std::unordered_map<core::OperationId, DetectorIdentity, core::OperationIdHash> entries_;
    std::map<core::OperationKind, std::size_t> copyHops_;

    friend DetectorIdentities collectDetectorIdentities(const core::Graph& graph);
};

core::ValueId canonicalCopyRoot(const core::Graph& graph, core::ValueId value);
DetectorIdentities collectDetectorIdentities(const core::Graph& graph);
DetectorRootKind detectorRootKind(const core::Graph& graph, core::ValueId value);
std::string_view detectorRootKindName(DetectorRootKind kind);

enum class TopReason : TopReasons {
    EventCone = 1 << 0,
    OutputConeOrPort = 1 << 1,
    LatchWrite = 1 << 2,
    UngatedCall = 1 << 3,
    SystemFunction = 1 << 4,
    DelayedDisplay = 1 << 5,
};

inline constexpr std::array topReasonKinds{
    TopReason::EventCone, TopReason::OutputConeOrPort, TopReason::LatchWrite,
    TopReason::UngatedCall, TopReason::SystemFunction, TopReason::DelayedDisplay,
};

struct OperationEvents {
    EventId selfEvent = 0;
    EventId userEvent = 0;
    EventId computeUserEvent = 0;
    TopReasons topReasons = 0;

    bool hasTopReason(TopReason reason) const noexcept
    {
        return (topReasons & static_cast<TopReasons>(reason)) != 0;
    }
};

// Event IDs and detector sets belong to the analyzed graph.
class EventAnalysis {
public:
    const OperationEvents* find(core::OperationId operation) const noexcept;
    const Event& event(EventId id) const { return events_.at(id); }
    std::size_t eventCount() const noexcept { return events_.size(); }
    std::span<const Event> domains() const noexcept { return events_; }
    std::span<const core::OperationId> operationOrder() const noexcept {
        return order_ ? std::span<const core::OperationId>(*order_) : std::span<const core::OperationId>{};
    }

    bool isComputeUse(core::OperationId consumer, std::size_t operandIndex) const noexcept;
    TopReasons outsideUserReasons(core::OperationId consumer, std::size_t operandIndex) const noexcept;

    // Reuse the operation event lattice to propagate events over a consumer DAG.
    void propagateEvents(std::span<const NodeId> reverseTopological, std::span<EventId> demands,
                         std::span<const std::vector<NodeId>> consumers);
    void joinEvents(std::span<const std::pair<std::size_t, EventId>> inputs, std::span<EventId> demands);

private:
    struct Slot {
        OperationEvents events;
        std::uint32_t generation = 0;
        TopReasons outputReasons = 0;
        TopReasons effectReason = 0;
        std::size_t outputUseOffset = static_cast<std::size_t>(-1);
        bool compute = false;
        bool event = false;
        bool output = false;
        bool delayedDisplay = false;

        bool isDelayedUse(std::size_t operandIndex) const noexcept;
        bool isComputeUse(std::size_t operandIndex) const noexcept;
        TopReasons outsideUserReasons(std::size_t operandIndex, bool outputLocal) const noexcept;
    };

    const Slot* lookup(core::OperationId operation) const noexcept;

    core::GraphId graph_;
    std::vector<Event> events_;
    // Joining domains appends only to events_. Immutable rows can be shared.
    std::shared_ptr<const std::vector<core::OperationId>> order_;
    std::shared_ptr<const std::vector<Slot>> operations_;
    std::vector<uint8_t> outputRecomputableUses_;

    friend EventAnalysis analyzeEvents(const core::Graph& graph, const Cones& cones,
                                      const DetectorIdentities* detectorIdentities);
};

std::string_view topReasonName(TopReason reason);
bool eventContains(const Event& superset, const Event& subset);
EventAnalysis analyzeEvents(const core::Graph& graph, const Cones& cones,
                            const DetectorIdentities* detectorIdentities = nullptr);
void checkEventDecodeFamilies(const core::Graph& graph, const Schedule& schedule, EventVerification& result,
                              const EventAnalysis* analysis = nullptr);

struct EventCensus {
    std::size_t computeOperations = 0;
    std::array<std::size_t, 3> selfEvents{};
    std::vector<std::size_t> userEvents;
    std::array<std::size_t, 1 << topReasonKinds.size()> topReasonCombinations{};
    std::size_t outputOnly = 0;
    std::size_t outputOnlyReturningToGate = 0;
    std::size_t returnsToGate = 0;
    std::map<std::pair<EventId, EventId>, std::size_t> crossEventEdges;
    std::size_t invariantCheckedEdges = 0;
    std::size_t invariantViolations = 0;
};

EventCensus collectEventCensus(const core::Graph& graph, const Cones& cones, const EventAnalysis& analysis);

} // namespace wolvrix::lib::transform::partition

#endif
