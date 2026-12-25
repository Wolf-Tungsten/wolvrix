#ifndef WOLVRIX_TRANSFORM_GRHSIM_EVENT_SESSION_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EVENT_SESSION_HPP

#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-partition/local.hpp"

namespace wolvrix::lib::transform::event_staged {
// The scheduler uses compact task signatures and bank operands. Keep that
// representation private so a later pass can still reuse the source graph.
struct DemandWorkspace {
    uint64_t instance, revision;
    std::shared_ptr<core::Design> lowered;

    core::Graph& graph(core::Graph& source) {
        if (instance != source.owner().instanceId() || revision != source.owner().revision())
            throw std::invalid_argument("Stale task demand workspace");
        return *lowered->findGraph(source.symbol());
    }
};

inline std::string demandKey(const core::Graph& graph) {
    return "grhsim.partition.demand/" + graph.symbol();
}

struct SessionPlan {
    const core::Design* owner;
    core::GraphId graph;
    uint64_t revision;
    partition::Schedule schedule;
    std::optional<partition::LocalPlan> local;
    std::optional<emit::Shape> shape;
    bool verified = false;
    std::optional<emit::Skeleton> skeleton;

    bool matches(const core::Graph& candidate) const {
        return owner == &candidate.owner() && graph == candidate.id() &&
               revision == candidate.owner().revision();
    }
};

inline std::string planSessionKey(const core::Graph& graph) {
    return "grhsim.partition.plan/" + graph.symbol();
}

} // namespace wolvrix::lib::transform::event_staged

#endif
