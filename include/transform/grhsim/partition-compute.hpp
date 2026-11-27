#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_COMPUTE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_COMPUTE_HPP

#include "core/transform.hpp"

#include <filesystem>

namespace wolvrix::lib::transform::grhsim {

struct PartitionComputeOptions {
    std::string top;
    uint32_t maxSupernodeNodes = 35;
    uint32_t mergeWhenSize = 5;
    std::filesystem::path trace;
};

class PartitionComputePass final : public core::Pass {
public:
    explicit PartitionComputePass(PartitionComputeOptions options = {});
    core::PassResult run() override;

private:
    PartitionComputeOptions options_;
};

} // namespace wolvrix::lib::transform::grhsim

#endif
