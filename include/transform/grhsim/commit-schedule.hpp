#ifndef WOLVRIX_TRANSFORM_GRHSIM_COMMIT_SCHEDULE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_COMMIT_SCHEDULE_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::grhsim {

struct ShadowPartition {
    std::string computeOwner;
    std::vector<core::OperationId> writers;
};

struct CommitBlock {
    std::size_t priority = 0;
    // A clocked block with no edges never fires. A level-sensitive block
    // checks every round and uses the individual writer enables.
    std::vector<core::ValueId> edges;
    bool levelSensitive = false;
    std::vector<core::OperationId> writers;
    std::vector<ShadowPartition> shadows;
};

struct CommitSchedule {
    core::DesignStamp stamp;
    std::vector<CommitBlock> blocks;
};

const CommitSchedule& requireCommitSchedule(const core::SessionStore* session,
                                           const core::Graph& graph);

} // namespace wolvrix::lib::transform::grhsim

#endif
