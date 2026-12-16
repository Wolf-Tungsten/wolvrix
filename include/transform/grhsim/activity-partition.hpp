#ifndef WOLVRIX_TRANSFORM_GRHSIM_ACTIVITY_PARTITION_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_ACTIVITY_PARTITION_HPP

#include "core/transform.hpp"

#include <filesystem>

namespace wolvrix::lib::transform::grhsim {

struct ActivityPartitionOptions {
    std::string top;
    uint32_t maxSupernodeNodes = 35;
    uint32_t mergeWhenSize = 5;
    std::filesystem::path trace;
    bool isolateRisingCalls = false;
    bool groupNextState = true;
    bool changeDrivenSystemTasks = true;
    bool absorbStateReads = true;
};

class ActivityPartitionPass final : public core::Pass {
public:
    explicit ActivityPartitionPass(ActivityPartitionOptions options = {});
    core::PassResult run() override;

private:
    ActivityPartitionOptions options_;
};

class EventFreeActivityPartitionPass final : public core::Pass {
public:
    explicit EventFreeActivityPartitionPass(ActivityPartitionOptions options = {});
    core::PassResult run() override;

private:
    ActivityPartitionOptions options_;
};

} // namespace wolvrix::lib::transform::grhsim

#endif
