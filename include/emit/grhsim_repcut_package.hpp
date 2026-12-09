#ifndef WOLVRIX_EMIT_GRHSIM_REPCUT_PACKAGE_HPP
#define WOLVRIX_EMIT_GRHSIM_REPCUT_PACKAGE_HPP

#include "core/emit.hpp"

namespace wolvrix::lib::emit
{
    class EmitGrhSimRepCutPackage : public core::Emit
    {
    public:
        using core::Emit::Emit;

    private:
        core::EmitResult emitImpl(const core::Design &design,
                                  std::span<const core::Graph *const> topGraphs,
                                  const core::EmitOptions &options) override;
    };
}

#endif
