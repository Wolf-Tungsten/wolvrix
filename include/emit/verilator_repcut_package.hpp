#ifndef WOLVRIX_EMIT_VERILATOR_REPCUT_PACKAGE_HPP
#define WOLVRIX_EMIT_VERILATOR_REPCUT_PACKAGE_HPP

#include "core/emit.hpp"

namespace wolvrix::lib::emit
{

    class EmitVerilatorRepCutPackage : public core::Emit
    {
    public:
        using core::Emit::Emit;

    private:
        core::EmitResult emitImpl(const wolvrix::lib::core::Design &design,
                            std::span<const wolvrix::lib::core::Graph *const> topGraphs,
                            const core::EmitOptions &options) override;
    };

} // namespace wolvrix::lib::emit

#endif // WOLVRIX_EMIT_VERILATOR_REPCUT_PACKAGE_HPP
