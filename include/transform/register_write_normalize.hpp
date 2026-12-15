#ifndef WOLVRIX_TRANSFORM_REGISTER_WRITE_NORMALIZE_HPP
#define WOLVRIX_TRANSFORM_REGISTER_WRITE_NORMALIZE_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{
    class RegisterWriteNormalizePass : public core::Pass
    {
    public:
        enum class Mode { ExtractGuards, FoldScalarWrites };
        explicit RegisterWriteNormalizePass(bool twoState = false);
        RegisterWriteNormalizePass(bool twoState, Mode mode);
        core::PassResult run() override;
        bool allowsFusedGraphPipeline() const noexcept override { return true; }
        std::unique_ptr<core::Pass> cloneGraphKernel() const override {
            return std::make_unique<RegisterWriteNormalizePass>(twoState_, mode_);
        }

    private:
        bool twoState_;
        Mode mode_;
    };
}

#endif
