#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EVENT_CENSUS_DIAGNOSTICS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_EVENT_CENSUS_DIAGNOSTICS_HPP

namespace slang {
class JsonWriter;
}

namespace wolvrix::lib::core {
class Graph;
}

namespace wolvrix::lib::transform::partition {
struct Cones;
class DetectorIdentities;
class EventAnalysis;
struct EventCensus;

void writeEventCensusDiagnostics(slang::JsonWriter& writer, const core::Graph& graph,
                                 const Cones& cones, const EventAnalysis& analysis,
                                 const EventCensus& census, const DetectorIdentities& identities);

} // namespace wolvrix::lib::transform::partition

#endif
