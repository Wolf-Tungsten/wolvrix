#ifndef WOLVRIX_EMIT_GRHSIM_REPCUT_UNIT_HPP
#define WOLVRIX_EMIT_GRHSIM_REPCUT_UNIT_HPP

#include "core/emit.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace wolvrix::lib::transform
{
    struct ActivityScheduleOptions;
}

namespace wolvrix::lib::emit::detail
{
    struct RepCutLogicStats
    {
        std::size_t identities = 0;
        std::size_t duplicates = 0;
    };

    // Only valid on the private GrhSIM clone before scheduling.
    RepCutLogicStats deduplicateRepCutLogic(wolvrix::lib::grh::Graph &graph);

    // Reuse the emitter's cached Stage 1 profile for the private unit schedule.
    void configureActivityPacking(const EmitOptions &options, transform::ActivityScheduleOptions &schedule);

    struct GrhSimRepCutPort
    {
        std::string graphName;
        std::string memberName;
        std::int64_t width = 0;
        bool input = false;
    };

    // clonedDesign belongs to the package emitter. Scheduling mutates only a
    // temporary unit clone, which is removed before this function returns.
    EmitResult emitGrhSimRepCutUnit(wolvrix::lib::grh::Design &clonedDesign,
                                    std::string_view graphName,
                                    std::string_view adapterName,
                                    std::span<const GrhSimRepCutPort> ports,
                                    const std::filesystem::path &packageDir,
                                    const EmitOptions &options,
                                    EmitDiagnostics *diagnostics);
}

#endif
