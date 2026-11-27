#ifndef WOLVRIX_TRANSFORM_REGISTER_WRITE_NORMALIZE_HPP
#define WOLVRIX_TRANSFORM_REGISTER_WRITE_NORMALIZE_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{
    // Opt-in two-state rewrite: extract guarded element assignments from
    // mux trees without increasing write-port count, removing identity leaves
    // only when no earlier write can
    // be exposed by removing that higher-priority identity assignment.
    class RegisterWriteNormalizePass : public core::Pass
    {
    public:
        explicit RegisterWriteNormalizePass(bool twoState = false);
        core::PassResult run() override;
        bool allowsFusedGraphPipeline() const noexcept override { return true; }
        std::unique_ptr<core::Pass> cloneGraphKernel() const override {
            return std::make_unique<RegisterWriteNormalizePass>(twoState_);
        }

    private:
        bool twoState_;
    };
}

#endif
