#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_COMMIT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_COMMIT_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::grhsim {

struct PartitionCommitOptions {
    std::string top;
};

class PartitionCommitPass final : public core::Pass {
public:
    explicit PartitionCommitPass(PartitionCommitOptions options = {});
    bool publishesStageMetadata() const noexcept override { return true; }
    core::PassResult run() override;

private:
    PartitionCommitOptions options_;
};

} // namespace wolvrix::lib::transform::grhsim

#endif
