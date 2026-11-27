#ifndef WOLVRIX_TRANSFORM_MEMORY_READ_RETIME_HPP
#define WOLVRIX_TRANSFORM_MEMORY_READ_RETIME_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    class MemoryReadRetimePass : public core::Pass
    {
    public:
        MemoryReadRetimePass();

        core::PassResult run() override;
        bool allowsFusedGraphPipeline() const noexcept override { return true; }
        std::unique_ptr<core::Pass> cloneGraphKernel() const override {
            return std::make_unique<MemoryReadRetimePass>();
        }
        void finishGraphKernels(std::span<const core::PassResult> results) override;
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_MEMORY_READ_RETIME_HPP
