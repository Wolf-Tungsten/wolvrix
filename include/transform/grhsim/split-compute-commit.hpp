#ifndef WOLVRIX_TRANSFORM_GRHSIM_SPLIT_COMPUTE_COMMIT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SPLIT_COMPUTE_COMMIT_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::grhsim {

struct SplitComputeCommitOptions {
    std::string top;
};

class SplitComputeCommitPass final : public core::Pass {
public:
    explicit SplitComputeCommitPass(SplitComputeCommitOptions options = {});
    bool publishesStageMetadata() const noexcept override { return true; }
    core::PassResult run() override;
private:
    SplitComputeCommitOptions options_;
};

}
#endif
