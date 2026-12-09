#ifndef WOLVRIX_EMIT_GRHSIM_CPP_HPP
#define WOLVRIX_EMIT_GRHSIM_CPP_HPP

#include "core/emit.hpp"
#include "emit/grhsim_execution_plan.hpp"

namespace wolvrix::lib::emit
{

    class EmitGrhSimCpp : public core::Emit
    {
    public:
        using core::Emit::Emit;

        // Reuses the normal planner, but stops before creating/removing files or
        // emitting C++ bodies. A failed analysis leaves plan empty. No runtime
        // measurements or generated/compiled code are inputs to this API.
        core::EmitResult analyzeExecutionPlan(const wolvrix::lib::core::Design &design,
                                        const core::EmitOptions &options,
                                        GrhSimExecutionPlan &plan);

    private:
        core::EmitResult emitImpl(const wolvrix::lib::core::Design &design,
                            std::span<const wolvrix::lib::core::Graph *const> topGraphs,
                            const core::EmitOptions &options) override;
        core::EmitResult prepareAndEmit(const wolvrix::lib::core::Design &design,
                                  std::span<const wolvrix::lib::core::Graph *const> topGraphs,
                                  const core::EmitOptions &options,
                                  GrhSimExecutionPlan *plan);
    };

} // namespace wolvrix::lib::emit

#endif // WOLVRIX_EMIT_GRHSIM_CPP_HPP
