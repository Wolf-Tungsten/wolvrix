#ifndef WOLVRIX_TRANSFORM_VERIFY_HPP
#define WOLVRIX_TRANSFORM_VERIFY_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    // Structural verifier for GRH graphs, including array types. Read-only: it
    // never mutates the design and reports every violation through
    // PassDiagnostics.
    class GrhVerifyPass : public core::Pass
    {
    public:
        GrhVerifyPass();

        core::PassResult run() override;
        bool allowsFusedGraphPipeline() const noexcept override { return true; }
        std::unique_ptr<core::Pass> cloneGraphKernel() const override {
            return std::make_unique<GrhVerifyPass>();
        }
        bool usesSourceGraphOrder() const noexcept override { return true; }
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_VERIFY_HPP
