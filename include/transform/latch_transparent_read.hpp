#pragma once

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    class LatchTransparentReadPass : public core::Pass
    {
    public:
        LatchTransparentReadPass();

        core::PassResult run() override;
        bool allowsFusedGraphPipeline() const noexcept override { return true; }
        std::unique_ptr<core::Pass> cloneGraphKernel() const override {
            return std::make_unique<LatchTransparentReadPass>();
        }
    };

} // namespace wolvrix::lib::transform
